/* End-to-end protocol test: an in-process client talks to the service over sealed records. */
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "ca/engine.h"
#include "ca/secure.h"
#include "ca/service.h"
#include "ca/sim.h"
#include "canadjust.pb.h"
#include "host_platform.h"
#include "mbedtls/ctr_drbg.h"
#include "mbedtls/entropy.h"
#include "mbedtls/pk.h"
#include "mbedtls/sha256.h"
#include "pb_decode.h"
#include "pb_encode.h"
#include "rtn_builder.h"
#include "support.h"

#define PB(x) canadjust_v1_##x

static sim_world_t world;
static engine_t *eng;
static svc_t *svc;
static host_platform_t hp;
static svc_link_t *g_link;
static char datadir[256];

/* client state */
static sec_session_t cs;
static uint8_t client_id[16], ltk[32];
static uint32_t next_id = 1;
#define INBOX 256
static uint8_t *inbox[INBOX];
static size_t inbox_len[INBOX];
static int inbox_n;
static PB(DeviceMsg) dm;

static int spi0(void *ctx, const uint8_t *tx, uint8_t *rx, size_t n) { return sim_world_spi(ctx, 0, tx, rx, n); }
static int spi1(void *ctx, const uint8_t *tx, uint8_t *rx, size_t n) { return sim_world_spi(ctx, 1, tx, rx, n); }
static void pin_cb(void *c, int pb, bool l) {
    (void)c;
    if (l && eng && (pb & 1)) engine_notify_irq(eng, pb >> 1);
}

static int link_send(void *t, const uint8_t *rec, size_t len) {
    (void)t;
    if (inbox_n >= INBOX) return CA_ERR_AGAIN;
    inbox[inbox_n] = malloc(len);
    memcpy(inbox[inbox_n], rec, len);
    inbox_len[inbox_n++] = len;
    return CA_OK;
}

static void tick(uint64_t us) {
    uint64_t end = g_test_now + us;
    while (g_test_now < end) {
        g_test_now += 200;
        sim_world_advance(&world, g_test_now);
        engine_poll(eng, g_test_now);
        if (g_test_now % 2000 == 0) svc_poll(svc, g_test_now);
    }
}

static void send_msg(PB(HostMsg) * m, bool plain) {
    static uint8_t buf[8192], rec[8300];
    pb_ostream_t os = pb_ostream_from_buffer(buf, sizeof buf);
    TEST_ASSERT_TRUE(pb_encode(&os, PB(HostMsg_fields), m));
    if (plain) {
        rec[0] = SEC_REC_PLAIN;
        memcpy(rec + 1, buf, os.bytes_written);
        svc_on_record(svc, g_link, rec, os.bytes_written + 1);
    } else {
        int n = sec_seal(&cs, buf, os.bytes_written, rec, sizeof rec);
        TEST_ASSERT_TRUE(n > 0);
        svc_on_record(svc, g_link, rec, (size_t)n);
    }
}

/* Decode next record; returns false when the inbox is empty. */
static bool next_dm(void) {
    if (!inbox_n) return false;
    uint8_t *r = inbox[0];
    size_t n = inbox_len[0];
    memmove(inbox, inbox + 1, sizeof(inbox[0]) * (size_t)(inbox_n - 1));
    memmove(inbox_len, inbox_len + 1, sizeof(inbox_len[0]) * (size_t)(inbox_n - 1));
    inbox_n--;
    uint8_t *pt;
    int len;
    if (r[0] == SEC_REC_PLAIN) {
        pt = r + 1;
        len = (int)n - 1;
    } else {
        len = sec_open(&cs, r, n, &pt);
        TEST_ASSERT_TRUE_MESSAGE(len >= 0, "device record failed to authenticate");
    }
    memset(&dm, 0, sizeof dm);
    pb_istream_t is = pb_istream_from_buffer(pt, (size_t)len);
    TEST_ASSERT_TRUE(pb_decode(&is, PB(DeviceMsg_fields), &dm));
    free(r);
    return true;
}

/* Send request and run until its response arrives (events are skipped). */
static PB(Response) * call(PB(HostMsg) * m, bool plain, uint64_t max_us) {
    m->id = next_id++;
    send_msg(m, plain);
    uint64_t end = g_test_now + max_us;
    for (;;) {
        while (next_dm())
            if (dm.which_m == PB(DeviceMsg_rsp_tag) && dm.m.rsp.id == m->id) return &dm.m.rsp;
        if (g_test_now >= end) break;
        tick(1000);
    }
    TEST_FAIL_MESSAGE("no response");
    return NULL;
}

static PB(HostMsg) req;
#define REQ(tag) (memset(&req, 0, sizeof req), req.which_body = PB(HostMsg_##tag##_tag), &req)

static void pair_and_auth(void) {
    uint8_t cpriv[32], cpub[32];
    sec_x25519_keypair(cpriv, cpub);
    ca_random(client_id, 16);
    PB(HostMsg) *m = REQ(pair_start);
    memcpy(m->body.pair_start.client_id.bytes, client_id, 16);
    m->body.pair_start.client_id.size = 16;
    memcpy(m->body.pair_start.client_pub.bytes, cpub, 32);
    m->body.pair_start.client_pub.size = 32;
    snprintf(m->body.pair_start.client_name, 32, "unit-test");
    PB(Response) *r = call(m, true, 100000);
    TEST_ASSERT_EQUAL(PB(OK), r->status);
    TEST_ASSERT_EQUAL(CA_OK, sec_pair_client(client_id, cpriv, cpub, r->body.pair.device_pub.bytes, r->body.pair.confirm.bytes, ltk));

    uint8_t cn[16];
    ca_random(cn, 16);
    m = REQ(auth_begin);
    memcpy(m->body.auth_begin.client_id.bytes, client_id, 16);
    m->body.auth_begin.client_id.size = 16;
    memcpy(m->body.auth_begin.client_nonce.bytes, cn, 16);
    m->body.auth_begin.client_nonce.size = 16;
    r = call(m, true, 100000);
    TEST_ASSERT_EQUAL(PB(OK), r->status);
    uint8_t dn[16], proof[32];
    memcpy(dn, r->body.auth_challenge.device_nonce.bytes, 16);
    sec_auth_client(&cs, ltk, cn, dn, proof);
    m = REQ(auth_proof);
    memcpy(m->body.auth_proof.mac.bytes, proof, 32);
    m->body.auth_proof.mac.size = 32;
    r = call(m, true, 100000);
    TEST_ASSERT_EQUAL(PB(OK), r->status);
    TEST_ASSERT_EQUAL(CA_OK, sec_auth_client_check(&cs, ltk, r->body.auth_ok.mac.bytes, r->body.auth_ok.mac.size));
}

static void boot(const char *scenario) {
    test_clock_install(1000000);
    snprintf(datadir, sizeof datadir, "/tmp/ca-svc-test-%d", (int)getpid());
    char cmd[300];
    snprintf(cmd, sizeof cmd, "rm -rf %s", datadir);
    system(cmd);
    TEST_ASSERT_EQUAL(CA_OK, sim_world_init(&world, scenario, g_test_now));
    sim_world_set_pin_cb(&world, pin_cb, NULL);
    engine_cfg_t c = {0};
    c.spi[0] = (mcp_spi_t){spi0, &world};
    c.spi[1] = (mcp_spi_t){spi1, &world};
    c.bus[0].nominal_bps = c.bus[1].nominal_bps = 500000;
    c.auto_pass = true;
    TEST_ASSERT_EQUAL(CA_OK, engine_create(&eng, &c));
    host_platform_init(&hp, datadir, "host");
    svc = svc_create(eng, &hp.plat, &world);
    TEST_ASSERT_NOT_NULL(svc);
    g_link = svc_link_open(svc, CA_T_WS, link_send, NULL, 1u << 20);
    memset(&cs, 0, sizeof cs);
    inbox_n = 0;
}

void setUp(void) {}
void tearDown(void) {
    while (inbox_n) free(inbox[--inbox_n]);
    svc_destroy(svc);
    engine_destroy(eng);
    sim_world_deinit(&world);
    test_clock_uninstall();
    char cmd[300];
    snprintf(cmd, sizeof cmd, "rm -rf %s", datadir);
    system(cmd);
}

/* ------------------------------------------------------------ tests */
static void test_hello_and_unauth_rejected(void) {
    boot("idle");
    PB(Response) *r = call(REQ(hello), true, 100000);
    TEST_ASSERT_EQUAL(PB(OK), r->status);
    TEST_ASSERT_EQUAL(1, r->body.hello.protocol_version);
    TEST_ASSERT_TRUE(r->body.hello.pairing_open);
    TEST_ASSERT_FALSE(r->body.hello.paired);
    TEST_ASSERT_TRUE(r->body.hello.sim);
    r = call(REQ(get_status), true, 100000);
    TEST_ASSERT_EQUAL(PB(ERR_AUTH), r->status);
}

static void test_pairing_closes_after_first_client(void) {
    boot("idle");
    pair_and_auth();
    PB(Response) *r = call(REQ(hello), false, 100000);
    TEST_ASSERT_TRUE(r->body.hello.paired);
    TEST_ASSERT_FALSE(r->body.hello.pairing_open);
    /* a second client (on its own link) cannot pair now */
    svc_link_t *mine = g_link;
    g_link = svc_link_open(svc, CA_T_BLE, link_send, NULL, 1u << 20);
    PB(HostMsg) *m = REQ(pair_start);
    m->body.pair_start.client_id.size = 16;
    m->body.pair_start.client_pub.size = 32;
    m->body.pair_start.client_pub.bytes[0] = 9;
    r = call(m, true, 100000);
    TEST_ASSERT_EQUAL(PB(ERR_NOT_PAIRING), r->status);
    svc_link_close(svc, g_link);
    g_link = mine;
    /* ... until the window is opened (button / authenticated request) */
    m = REQ(open_pairing);
    m->body.open_pairing.seconds = 30;
    TEST_ASSERT_EQUAL(PB(OK), call(m, false, 100000)->status);
    TEST_ASSERT_TRUE(svc_pairing_open(svc));
    tick(31000000);
    TEST_ASSERT_FALSE(svc_pairing_open(svc));
}

static void test_status_and_persisted_clients(void) {
    boot("idle");
    pair_and_auth();
    tick(1500000);
    PB(Response) *r = call(REQ(get_status), false, 100000);
    TEST_ASSERT_EQUAL(PB(OK), r->status);
    PB(DeviceStatus) *d = &r->body.status_rsp;
    TEST_ASSERT_EQUAL(PB(MODE_IDLE), d->mode);
    TEST_ASSERT_EQUAL(2, d->buses_count);
    TEST_ASSERT_TRUE(d->buses[0].rx_fps > 500);
    TEST_ASSERT_TRUE(d->sim);
    TEST_ASSERT_EQUAL_STRING("idle", d->scenario);
    r = call(REQ(list_clients), false, 100000);
    TEST_ASSERT_EQUAL(1, r->body.clients.clients_count);
    TEST_ASSERT_EQUAL_STRING("unit-test", r->body.clients.clients[0].name);
    TEST_ASSERT_TRUE(r->body.clients.clients[0].connected);
}

/* a new client on an always-open link (USB serial) starts with a plain Hello */
static void test_plain_hello_resets_session(void) {
    boot("idle");
    pair_and_auth();
    memset(&cs, 0, sizeof cs); /* new host process: no session keys */
    PB(Response) *r = call(REQ(hello), true, 100000);
    TEST_ASSERT_EQUAL(PB(OK), r->status);
    TEST_ASSERT_TRUE(r->body.hello.paired);
    r = call(REQ(get_status), true, 100000);
    TEST_ASSERT_EQUAL(PB(ERR_AUTH), r->status); /* must authenticate again */
}

static void test_tampered_record_ignored(void) {
    boot("idle");
    pair_and_auth();
    static uint8_t buf[256], rec[300];
    PB(HostMsg) *m = REQ(get_status);
    m->id = 99;
    pb_ostream_t os = pb_ostream_from_buffer(buf, sizeof buf);
    pb_encode(&os, PB(HostMsg_fields), m);
    int n = sec_seal(&cs, buf, os.bytes_written, rec, sizeof rec);
    rec[n - 1] ^= 1;
    svc_on_record(svc, g_link, rec, (size_t)n);
    tick(5000);
    TEST_ASSERT_FALSE(next_dm());
}

static void test_frames_and_stats_stream(void) {
    boot("idle");
    pair_and_auth();
    PB(HostMsg) *m = REQ(subscribe);
    m->body.subscribe.frames = true;
    m->body.subscribe.id_stats = true;
    m->body.subscribe.stats_hz = 10;
    TEST_ASSERT_EQUAL(PB(OK), call(m, false, 100000)->status);
    tick(1000000);
    int batches = 0, frames = 0, stats = 0, status = 0;
    while (next_dm()) {
        if (dm.which_m != PB(DeviceMsg_evt_tag)) continue;
        PB(Event) *e = &dm.m.evt;
        if (e->which_body == PB(Event_frames_tag)) {
            batches++;
            frames += (int)e->body.frames.count;
            /* records decode */
            uint32_t o = 0, k = 0;
            while (o + 10 <= e->body.frames.records.size) {
                o += 10u + e->body.frames.records.bytes[o + 6];
                k++;
            }
            TEST_ASSERT_EQUAL(e->body.frames.count, k);
        } else if (e->which_body == PB(Event_id_stats_tag)) {
            stats += (int)e->body.id_stats.stats_count;
        } else if (e->which_body == PB(Event_status_tag)) {
            status++;
        }
    }
    TEST_ASSERT_TRUE(batches > 10);
    TEST_ASSERT_TRUE(frames > 1000);
    TEST_ASSERT_TRUE(stats >= 56);
    TEST_ASSERT_TRUE(status >= 1);
}

static void test_scanner_requests(void) {
    boot("abs_fault");
    pair_and_auth();
    PB(Response) *r = call(REQ(read_vin), false, 3000000);
    TEST_ASSERT_EQUAL(PB(OK), r->status);
    TEST_ASSERT_EQUAL_STRING("1HGCM82633ASIM001", r->body.vin.vin);
    PB(HostMsg) *m = REQ(read_dtc);
    r = call(m, false, 3000000);
    TEST_ASSERT_EQUAL(2, r->body.dtcs.dtcs_count);
    TEST_ASSERT_EQUAL_STRING("P0301", r->body.dtcs.dtcs[0].text);
    m = REQ(read_dtc);
    m->body.read_dtc.tx_id = 0x760;
    r = call(m, false, 3000000);
    TEST_ASSERT_EQUAL(1, r->body.dtcs.dtcs_count);
    TEST_ASSERT_EQUAL_STRING("C0035", r->body.dtcs.dtcs[0].text);
    r = call(REQ(read_readiness), false, 3000000);
    TEST_ASSERT_EQUAL(PB(OK), r->status);
    TEST_ASSERT_TRUE(r->body.readiness.responses_count >= 1);
    m = REQ(raw_request);
    m->body.raw_request.tx_id = 0x726;
    m->body.raw_request.data.bytes[0] = 0x22;
    m->body.raw_request.data.bytes[1] = 0xF1;
    m->body.raw_request.data.bytes[2] = 0x87;
    m->body.raw_request.data.size = 3;
    r = call(m, false, 3000000);
    TEST_ASSERT_EQUAL(PB(OK), r->status);
    TEST_ASSERT_EQUAL_HEX8(0x62, r->body.raw.responses[0].data.bytes[0]);
    m = REQ(clear_dtc);
    r = call(m, false, 3000000);
    TEST_ASSERT_EQUAL(PB(OK), r->status);
    m = REQ(scan_modules);
    r = call(m, false, 5000000);
    TEST_ASSERT_EQUAL(6, r->body.modules.modules_count);
}

static void test_rules_roundtrip_and_persist(void) {
    boot("idle");
    pair_and_auth();
    PB(HostMsg) *m = REQ(set_rules);
    m->body.set_rules.rules_count = 1;
    PB(Rule) *x = &m->body.set_rules.rules[0];
    x->id = 7;
    x->dir = PB(DIR_T2V);
    x->action = PB(RULE_BLOCK);
    x->enabled = true;
    x->match_payload = true;
    x->isotp_offset = true;
    x->payload_value = 0x14;
    x->payload_mask = 0xFF;
    snprintf(x->label, sizeof x->label, "block clear DTC");
    TEST_ASSERT_EQUAL(PB(OK), call(m, false, 100000)->status);
    PB(Response) *r = call(REQ(get_rules), false, 100000);
    TEST_ASSERT_EQUAL(1, r->body.rules.rules_count);
    TEST_ASSERT_EQUAL_STRING("block clear DTC", r->body.rules.rules[0].label);
    /* persisted: a fresh service on the same data dir restores it */
    svc_destroy(svc);
    engine_set_rules(eng, 0, NULL, 0);
    svc = svc_create(eng, &hp.plat, &world);
    eng_rule_t rr[2];
    TEST_ASSERT_EQUAL(1, engine_get_rules(eng, NULL, rr, 2));
    TEST_ASSERT_EQUAL(0x14, rr[0].payload_value);
    g_link = svc_link_open(svc, CA_T_WS, link_send, NULL, 1u << 20);
}

static uint32_t build_oil_reset(uint8_t *img, const char *vin) {
    rb_t b;
    rb_init(&b);
    rb_cleanup(&b, 0x726, 0x72E, false);
    uint8_t s3[] = {0x10, 0x03}, wr[] = {0x2E, 0x01, 0x01, 100}, s1[] = {0x10, 0x01};
    rb_req_bytes(&b, 0x726, 0x72E, s3, 2);
    rb_req_bytes(&b, 0x726, 0x72E, wr, 4);
    rb_req_bytes(&b, 0x726, 0x72E, s1, 2);
    return rb_build(&b, img, RTN_FLAG_MODIFIES_VEHICLE, RTN_SYS_BCM, "Oil life reset", vin);
}

static void put_routine(const uint8_t *img, uint32_t n, const char *vin) {
    for (uint32_t off = 0; off < n; off += 700) {
        PB(HostMsg) *m = REQ(put_routine);
        snprintf(m->body.put_routine.vin, 18, "%s", vin);
        memcpy(m->body.put_routine.uuid.bytes, img + 12, 16);
        m->body.put_routine.uuid.size = 16;
        m->body.put_routine.offset = off;
        m->body.put_routine.total = n;
        uint32_t k = CA_MIN(700u, n - off);
        memcpy(m->body.put_routine.chunk.bytes, img + off, k);
        m->body.put_routine.chunk.size = (pb_size_t)k;
        PB(Response) *r = call(m, false, 100000);
        TEST_ASSERT_EQUAL_MESSAGE(PB(OK), r->status, r->error);
    }
}

static void test_routine_store_and_run(void) {
    boot("idle");
    pair_and_auth();
    TEST_ASSERT_EQUAL_STRING("1HGCM82633ASIM001", call(REQ(read_vin), false, 3000000)->body.vin.vin);
    static uint8_t img[RTN_MAX_IMAGE];
    uint32_t n = build_oil_reset(img, "1HGCM8*");
    put_routine(img, n, "1HGCM82633ASIM001");
    PB(Response) *r = call(REQ(list_vehicles), false, 100000);
    TEST_ASSERT_EQUAL(1, r->body.vehicles.vehicles_count);
    TEST_ASSERT_EQUAL(1, r->body.vehicles.vehicles[0].routines);
    PB(HostMsg) *m = REQ(list_routines);
    snprintf(m->body.list_routines.vin, 18, "1HGCM82633ASIM001");
    r = call(m, false, 100000);
    TEST_ASSERT_EQUAL(1, r->body.routines.routines_count);
    TEST_ASSERT_EQUAL_STRING("Oil life reset", r->body.routines.routines[0].name);
    TEST_ASSERT_EQUAL(RTN_SYS_BCM, r->body.routines.routines[0].system);
    /* read back */
    m = REQ(get_routine);
    snprintf(m->body.get_routine.vin, 18, "1HGCM82633ASIM001");
    memcpy(m->body.get_routine.uuid.bytes, img + 12, 16);
    m->body.get_routine.uuid.size = 16;
    r = call(m, false, 100000);
    TEST_ASSERT_EQUAL(n, r->body.routine_chunk.total);
    TEST_ASSERT_EQUAL_MEMORY(img, r->body.routine_chunk.chunk.bytes, r->body.routine_chunk.chunk.size);
    /* run */
    m = REQ(run_routine);
    snprintf(m->body.run_routine.vin, 18, "1HGCM82633ASIM001");
    memcpy(m->body.run_routine.uuid.bytes, img + 12, 16);
    m->body.run_routine.uuid.size = 16;
    TEST_ASSERT_EQUAL(PB(OK), call(m, false, 100000)->status);
    bool done = false;
    for (int i = 0; i < 300 && !done; i++) {
        tick(10000);
        while (next_dm())
            if (dm.which_m == PB(DeviceMsg_evt_tag) && dm.m.evt.which_body == PB(Event_routine_tag) &&
                dm.m.evt.body.routine.state == RTN_ST_DONE)
                done = true;
    }
    TEST_ASSERT_TRUE(done);
    char st[600];
    sim_world_status(&world, st, sizeof st);
    TEST_ASSERT_NOT_NULL(strstr(st, "oil_reset=1"));
    /* delete */
    m = REQ(delete_routine);
    snprintf(m->body.delete_routine.vin, 18, "1HGCM82633ASIM001");
    memcpy(m->body.delete_routine.uuid.bytes, img + 12, 16);
    m->body.delete_routine.uuid.size = 16;
    TEST_ASSERT_EQUAL(PB(OK), call(m, false, 100000)->status);
}

static void test_corrupt_routine_rejected(void) {
    boot("idle");
    pair_and_auth();
    static uint8_t img[RTN_MAX_IMAGE];
    uint32_t n = build_oil_reset(img, NULL);
    img[n - 3] ^= 0x55; /* break CRC */
    PB(HostMsg) *m = REQ(put_routine);
    memcpy(m->body.put_routine.uuid.bytes, img + 12, 16);
    m->body.put_routine.uuid.size = 16;
    m->body.put_routine.total = n;
    memcpy(m->body.put_routine.chunk.bytes, img, n);
    m->body.put_routine.chunk.size = (pb_size_t)n;
    TEST_ASSERT_EQUAL(PB(ERR_INVALID), call(m, false, 100000)->status);
}

static void sign_dev(const uint8_t sha[32], uint8_t *sig, size_t *slen) {
    mbedtls_pk_context pk;
    mbedtls_entropy_context ent;
    mbedtls_ctr_drbg_context drbg;
    mbedtls_pk_init(&pk);
    mbedtls_entropy_init(&ent);
    mbedtls_ctr_drbg_init(&drbg);
    TEST_ASSERT_EQUAL(0, mbedtls_ctr_drbg_seed(&drbg, mbedtls_entropy_func, &ent, NULL, 0));
    TEST_ASSERT_EQUAL(0, mbedtls_pk_parse_keyfile(&pk, CA_DEV_KEY, NULL, mbedtls_ctr_drbg_random, &drbg));
    TEST_ASSERT_EQUAL(0, mbedtls_pk_sign(&pk, MBEDTLS_MD_SHA256, sha, 32, sig, 80, slen, mbedtls_ctr_drbg_random, &drbg));
    mbedtls_pk_free(&pk);
    mbedtls_ctr_drbg_free(&drbg);
    mbedtls_entropy_free(&ent);
}

static void ota_run(bool corrupt_sig, int expect_status) {
    static uint8_t image[20000];
    for (size_t i = 0; i < sizeof image; i++) image[i] = (uint8_t)(i * 31);
    uint8_t sha[32], sig[80];
    size_t slen;
    mbedtls_sha256(image, sizeof image, sha, 0);
    sign_dev(sha, sig, &slen);
    if (corrupt_sig) sig[slen - 2] ^= 1;
    PB(HostMsg) *m = REQ(ota_begin);
    m->body.ota_begin.size = sizeof image;
    memcpy(m->body.ota_begin.sha256.bytes, sha, 32);
    m->body.ota_begin.sha256.size = 32;
    memcpy(m->body.ota_begin.signature.bytes, sig, slen);
    m->body.ota_begin.signature.size = (pb_size_t)slen;
    TEST_ASSERT_EQUAL(PB(OK), call(m, false, 100000)->status);
    for (uint32_t off = 0; off < sizeof image; off += 2048) {
        m = REQ(ota_chunk);
        m->body.ota_chunk.offset = off;
        uint32_t k = CA_MIN(2048u, (uint32_t)sizeof image - off);
        memcpy(m->body.ota_chunk.data.bytes, image + off, k);
        m->body.ota_chunk.data.size = (pb_size_t)k;
        TEST_ASSERT_EQUAL(PB(OK), call(m, false, 100000)->status);
    }
    PB(Response) *r = call(REQ(ota_end), false, 100000);
    TEST_ASSERT_EQUAL(expect_status, r->status);
}

static void test_ota_signed_accepted(void) {
    boot("idle");
    pair_and_auth();
    ota_run(false, PB(OK));
    TEST_ASSERT_EQUAL(1, hp.ota_committed);
    TEST_ASSERT_EQUAL(1, hp.reboots);
}

static void test_ota_bad_signature_rejected(void) {
    boot("idle");
    pair_and_auth();
    ota_run(true, PB(ERR_AUTH));
    TEST_ASSERT_EQUAL(0, hp.ota_committed);
}

static void test_profile_and_wifi(void) {
    boot("idle");
    pair_and_auth();
    PB(HostMsg) *m = REQ(set_profile);
    m->body.set_profile.profile = PB(PROFILE_BT_ONLY);
    TEST_ASSERT_EQUAL(PB(OK), call(m, false, 100000)->status);
    m = REQ(add_wifi);
    snprintf(m->body.add_wifi.ssid, 33, "HomeNetwork");
    snprintf(m->body.add_wifi.psk, 65, "hunter2hunter2");
    TEST_ASSERT_EQUAL(PB(ERR_STATE), call(m, false, 100000)->status);
    m = REQ(set_profile);
    m->body.set_profile.profile = PB(PROFILE_CONNECTED);
    call(m, false, 100000);
    m = REQ(add_wifi);
    snprintf(m->body.add_wifi.ssid, 33, "HomeNetwork");
    snprintf(m->body.add_wifi.psk, 65, "hunter2hunter2");
    m->body.add_wifi.priority = 1;
    TEST_ASSERT_EQUAL(PB(OK), call(m, false, 100000)->status);
    PB(Response) *r = call(REQ(list_wifi), false, 100000);
    TEST_ASSERT_EQUAL(1, r->body.wifi_nets.nets_count);
    TEST_ASSERT_EQUAL_STRING("HomeNetwork", r->body.wifi_nets.nets[0].ssid);
    r = call(REQ(scan_wifi), false, 100000);
    TEST_ASSERT_TRUE(r->body.wifi_nets.nets_count >= 1);
}

static void test_sim_control_and_learn(void) {
    boot("idle");
    pair_and_auth();
    PB(HostMsg) *m = REQ(set_mode);
    m->body.set_mode.mode = PB(MODE_LEARN);
    TEST_ASSERT_EQUAL(PB(OK), call(m, false, 100000)->status);
    m = REQ(subscribe);
    m->body.subscribe.learn = true;
    call(m, false, 100000);
    m = REQ(sim_control);
    snprintf(m->body.sim_control.tool_script, 24, "oil_reset");
    PB(Response) *r = call(m, false, 100000);
    TEST_ASSERT_EQUAL(PB(OK), r->status);
    TEST_ASSERT_TRUE(r->body.sim.scenarios_count > 5);
    tick(3000000);
    int learn_frames = 0;
    while (next_dm())
        if (dm.which_m == PB(DeviceMsg_evt_tag) && dm.m.evt.which_body == PB(Event_frames_tag) && dm.m.evt.body.frames.learn)
            learn_frames += (int)dm.m.evt.body.frames.count;
    TEST_ASSERT_TRUE(learn_frames >= 6);
    char st[600];
    sim_world_status(&world, st, sizeof st);
    TEST_ASSERT_NOT_NULL(strstr(st, "oil_reset=1")); /* bridged through the device */
    r = call(REQ(learn_fetch), false, 100000);
    TEST_ASSERT_TRUE(r->body.learn_frames.count >= 6);
}

static void test_sgw_detection_vs_silent(void) {
    /* CADJ-52: SGW vehicle returns NRC 0x33 for non-OBD modules and sets gateway_suspected */
    boot("sgw");
    pair_and_auth();
    PB(HostMsg) *m = REQ(scan_modules);
    PB(Response) *r = call(m, false, 15000000);
    TEST_ASSERT_EQUAL(PB(OK), r->status);
    TEST_ASSERT_TRUE(r->body.modules.gateway_suspected);
    TEST_ASSERT_NOT_NULL(strstr(r->body.modules.gateway_note, "0x33"));
    int blocked = 0, accessible = 0;
    for (pb_size_t i = 0; i < r->body.modules.modules_count; i++) {
        if (r->body.modules.modules[i].blocked) {
            TEST_ASSERT_EQUAL(0x33, r->body.modules.modules[i].nrc);
            blocked++;
        } else {
            accessible++;
        }
    }
    TEST_ASSERT_TRUE(accessible >= 1); /* ENGINE/TRANS OBD modules still respond */
    TEST_ASSERT_TRUE(blocked >= 4);    /* ABS, EPB, BCM, SRS blocked by SGW */

    /* Silent bus ("no response") must NOT be misclassified as gateway blocking */
    TEST_ASSERT_EQUAL(CA_OK, sim_world_set_scenario(&world, "silent"));
    m = REQ(scan_modules);
    r = call(m, false, 15000000);
    TEST_ASSERT_EQUAL(PB(OK), r->status);
    TEST_ASSERT_EQUAL(0, r->body.modules.modules_count);
    TEST_ASSERT_FALSE(r->body.modules.gateway_suspected);
}

static void test_routine_disconnect_aborts_and_cleans_up(void) {
    /* CADJ-53: transport disconnect mid-routine aborts and runs guaranteed cleanup (TP_STOP + 0x10 01) */
    boot("idle");
    pair_and_auth();
    static uint8_t img[RTN_MAX_IMAGE];
    rb_t b;
    rb_init(&b);
    uint8_t s3[] = {0x10, 0x03};
    rb_req_bytes(&b, 0x760, 0x768, s3, 2); /* auto-registered for cleanup even without explicit rb_cleanup */
    rb_tp(&b, 0x760, 500);
    rb_u32op(&b, RTN_OP_WAIT, 5000);
    uint32_t n = rb_build(&b, img, RTN_FLAG_MODIFIES_VEHICLE | RTN_FLAG_REQUIRE_STATIONARY, RTN_SYS_ABS, "ABS bleed", NULL);
    put_routine(img, n, "1HGCM82633ASIM001");

    PB(HostMsg) *m = REQ(run_routine);
    snprintf(m->body.run_routine.vin, 18, "1HGCM82633ASIM001");
    memcpy(m->body.run_routine.uuid.bytes, img + 12, 16);
    m->body.run_routine.uuid.size = 16;
    m->body.run_routine.skip_vin_check = true;
    TEST_ASSERT_EQUAL(PB(OK), call(m, false, 100000)->status);

    /* Let precondition check and 10 03 complete, entering the 5s wait */
    tick(400000);
    eng_status_t st;
    engine_status(eng, &st);
    TEST_ASSERT_TRUE(st.routine_active);

    /* Simulate BLE/Wi-Fi transport drop mid-routine */
    svc_link_close(svc, g_link);
    g_link = NULL;
    tick(200000);
    engine_status(eng, &st);
    TEST_ASSERT_FALSE(st.routine_active);
}

static void test_routine_live_precondition_mid_run(void) {
    /* CADJ-53: live preconditions checked before AND during the run */
    boot("idle");
    pair_and_auth();
    static uint8_t img[RTN_MAX_IMAGE];
    rb_t b;
    rb_init(&b);
    uint8_t s3[] = {0x10, 0x03};
    rb_req_bytes(&b, 0x760, 0x768, s3, 2);
    rb_u32op(&b, RTN_OP_WAIT, 4000);
    uint32_t n = rb_build(&b, img, RTN_FLAG_MODIFIES_VEHICLE | RTN_FLAG_REQUIRE_STATIONARY, RTN_SYS_ABS, "EPB service", NULL);
    put_routine(img, n, "1HGCM82633ASIM001");

    PB(HostMsg) *m = REQ(run_routine);
    snprintf(m->body.run_routine.vin, 18, "1HGCM82633ASIM001");
    memcpy(m->body.run_routine.uuid.bytes, img + 12, 16);
    m->body.run_routine.uuid.size = 16;
    m->body.run_routine.skip_vin_check = true;
    TEST_ASSERT_EQUAL(PB(OK), call(m, false, 100000)->status);

    /* Passes initial stationary check and enters 4s wait */
    tick(400000);
    eng_status_t st;
    engine_status(eng, &st);
    TEST_ASSERT_TRUE(st.routine_active);

    /* Vehicle starts moving mid-routine */
    TEST_ASSERT_EQUAL(CA_OK, sim_world_set_scenario(&world, "drive_cycle"));
    bool pre_failed = false;
    for (int i = 0; i < 200 && !pre_failed; i++) {
        tick(10000);
        while (next_dm()) {
            if (dm.which_m == PB(DeviceMsg_evt_tag) && dm.m.evt.which_body == PB(Event_routine_tag) &&
                dm.m.evt.body.routine.state == RTN_ST_FAILED &&
                dm.m.evt.body.routine.result == RTN_RES_PRECONDITION) {
                pre_failed = true;
            }
        }
    }
    TEST_ASSERT_TRUE(pre_failed);
}

static void test_routine_nrc_and_security_gate(void) {
    /* CADJ-53: fault-injection (ECU NRC) and 0x27 security step never replayed */
    boot("idle");
    pair_and_auth();
    static uint8_t img[RTN_MAX_IMAGE];

    /* 1. Write DID without extended session -> ECU returns NRC 0x7F */
    rb_t b;
    rb_init(&b);
    uint8_t wr[] = {0x2E, 0x01, 0x01, 100};
    rb_req_bytes(&b, 0x726, 0x72E, wr, 4);
    uint32_t n = rb_build(&b, img, RTN_FLAG_MODIFIES_VEHICLE, RTN_SYS_BCM, "Bad write", NULL);
    put_routine(img, n, "1HGCM82633ASIM001");

    PB(HostMsg) *m = REQ(run_routine);
    snprintf(m->body.run_routine.vin, 18, "1HGCM82633ASIM001");
    memcpy(m->body.run_routine.uuid.bytes, img + 12, 16);
    m->body.run_routine.uuid.size = 16;
    m->body.run_routine.skip_vin_check = true;
    TEST_ASSERT_EQUAL(PB(OK), call(m, false, 100000)->status);

    bool saw_nrc = false;
    uint32_t got_nrc = 0;
    for (int i = 0; i < 200 && !saw_nrc; i++) {
        tick(10000);
        while (next_dm()) {
            if (dm.which_m == PB(DeviceMsg_evt_tag) && dm.m.evt.which_body == PB(Event_routine_tag) &&
                dm.m.evt.body.routine.state == RTN_ST_FAILED &&
                dm.m.evt.body.routine.result == RTN_RES_NRC) {
                saw_nrc = true;
                got_nrc = dm.m.evt.body.routine.nrc;
            }
        }
    }
    TEST_ASSERT_TRUE(saw_nrc);
    TEST_ASSERT_EQUAL(0x7F, got_nrc);

    /* 2. Routine containing raw 0x27 SecurityAccess stops with RTN_RES_SECURITY */
    rb_init(&b);
    uint8_t sec[] = {0x27, 0x01};
    rb_req_bytes(&b, 0x752, 0x75A, sec, 2);
    n = rb_build(&b, img, RTN_FLAG_SECURITY_ACCESS | RTN_FLAG_MODIFIES_VEHICLE, RTN_SYS_ABS, "EPB 0x27", NULL);
    img[12] ^= 0x55; /* distinct UUID */
    rtn_seal(img, n);
    put_routine(img, n, "1HGCM82633ASIM001");

    m = REQ(run_routine);
    snprintf(m->body.run_routine.vin, 18, "1HGCM82633ASIM001");
    memcpy(m->body.run_routine.uuid.bytes, img + 12, 16);
    m->body.run_routine.uuid.size = 16;
    m->body.run_routine.skip_vin_check = true;
    TEST_ASSERT_EQUAL(PB(OK), call(m, false, 100000)->status);

    bool saw_sec = false;
    for (int i = 0; i < 200 && !saw_sec; i++) {
        tick(10000);
        while (next_dm()) {
            if (dm.which_m == PB(DeviceMsg_evt_tag) && dm.m.evt.which_body == PB(Event_routine_tag) &&
                dm.m.evt.body.routine.state == RTN_ST_FAILED &&
                dm.m.evt.body.routine.result == RTN_RES_SECURITY) {
                saw_sec = true;
            }
        }
    }
    TEST_ASSERT_TRUE(saw_sec);
}

int main(void) {
    setenv("CA_QUIET", "1", 1);
    UNITY_BEGIN();
    RUN_TEST(test_hello_and_unauth_rejected);
    RUN_TEST(test_pairing_closes_after_first_client);
    RUN_TEST(test_status_and_persisted_clients);
    RUN_TEST(test_plain_hello_resets_session);
    RUN_TEST(test_tampered_record_ignored);
    RUN_TEST(test_frames_and_stats_stream);
    RUN_TEST(test_scanner_requests);
    RUN_TEST(test_rules_roundtrip_and_persist);
    RUN_TEST(test_routine_store_and_run);
    RUN_TEST(test_corrupt_routine_rejected);
    RUN_TEST(test_ota_signed_accepted);
    RUN_TEST(test_ota_bad_signature_rejected);
    RUN_TEST(test_profile_and_wifi);
    RUN_TEST(test_sim_control_and_learn);
    RUN_TEST(test_sgw_detection_vs_silent);
    RUN_TEST(test_routine_disconnect_aborts_and_cleans_up);
    RUN_TEST(test_routine_live_precondition_mid_run);
    RUN_TEST(test_routine_nrc_and_security_gate);
    return UNITY_END();
}
