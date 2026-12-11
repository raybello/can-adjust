/*
 * Automated host soak test (CADJ-15 / M1.10):
 * Drives ~80% simulated CAN load on both CAN1 (vehicle) and CAN2 (tool) in
 * PASS_THROUGH mode with an authenticated streaming client attached, and
 * verifies zero crashes, zero auth/decode errors, high sustained bus load,
 * and bounded drop accounting.
 *
 * Default duration is 2 s of simulated time (fast for CTest). Override with
 * CA_SOAK_SECONDS=86400 for a full 24-hour soak run.
 */
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "ca/engine.h"
#include "ca/secure.h"
#include "ca/service.h"
#include "ca/sim.h"
#include "canadjust.pb.h"
#include "host_platform.h"
#include "pb_decode.h"
#include "pb_encode.h"
#include "support.h"

#define PB(x) canadjust_v1_##x

static sim_world_t world;
static engine_t *eng;
static svc_t *svc;
static host_platform_t hp;
static svc_link_t *g_link;
static char datadir[256];
static swnode_t load_node[CA_BUS_COUNT];

static sec_session_t cs;
static uint8_t client_id[16], ltk[32];
static uint32_t next_id = 1;

static uint64_t g_records_rx;
static uint64_t g_stream_frames;
static uint64_t g_stream_drops;
static uint64_t g_idstat_events;
static uint64_t g_status_events;
static uint32_t g_last_rsp_id;
static PB(Status) g_last_rsp_status;
static bool g_got_rsp;
static PB(Response) g_last_rsp;

static int spi0(void *ctx, const uint8_t *tx, uint8_t *rx, size_t n) { return sim_world_spi(ctx, 0, tx, rx, n); }
static int spi1(void *ctx, const uint8_t *tx, uint8_t *rx, size_t n) { return sim_world_spi(ctx, 1, tx, rx, n); }
static void pin_cb(void *c, int pb, bool l) {
    (void)c;
    if (l && eng && (pb & 1)) engine_notify_irq(eng, pb >> 1);
}

static int link_send(void *t, const uint8_t *rec, size_t len) {
    (void)t;
    static uint8_t tmp[16384];
    static PB(DeviceMsg) dm;
    if (len > sizeof tmp) return CA_ERR_NO_SPACE;
    memcpy(tmp, rec, len);
    uint8_t *pt = NULL;
    int plen = 0;
    if (tmp[0] == SEC_REC_PLAIN) {
        pt = tmp + 1;
        plen = (int)len - 1;
    } else {
        plen = sec_open(&cs, tmp, len, &pt);
        TEST_ASSERT_TRUE_MESSAGE(plen >= 0, "soak: device record failed authentication");
    }
    memset(&dm, 0, sizeof dm);
    pb_istream_t is = pb_istream_from_buffer(pt, (size_t)plen);
    TEST_ASSERT_TRUE_MESSAGE(pb_decode(&is, PB(DeviceMsg_fields), &dm), "soak: DeviceMsg decode failed");
    g_records_rx++;
    if (dm.which_m == PB(DeviceMsg_rsp_tag)) {
        g_last_rsp = dm.m.rsp;
        g_last_rsp_id = dm.m.rsp.id;
        g_last_rsp_status = dm.m.rsp.status;
        g_got_rsp = true;
    } else if (dm.which_m == PB(DeviceMsg_evt_tag)) {
        if (dm.m.evt.which_body == PB(Event_frames_tag)) {
            g_stream_frames += dm.m.evt.body.frames.count;
            g_stream_drops += dm.m.evt.body.frames.dropped;
        } else if (dm.m.evt.which_body == PB(Event_id_stats_tag)) {
            g_idstat_events++;
        } else if (dm.m.evt.which_body == PB(Event_status_tag)) {
            g_status_events++;
        }
    }
    return CA_OK;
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

static void step(uint64_t us) {
    uint64_t end = g_test_now + us;
    while (g_test_now < end) {
        g_test_now += 200;
        sim_world_advance(&world, g_test_now);
        engine_poll(eng, g_test_now);
        if (g_test_now % 2000 == 0) svc_poll(svc, g_test_now);
    }
}

static void call_req(PB(HostMsg) * m, bool plain) {
    m->id = next_id++;
    g_got_rsp = false;
    send_msg(m, plain);
    for (int i = 0; i < 200 && !g_got_rsp; i++) step(1000);
    TEST_ASSERT_TRUE_MESSAGE(g_got_rsp, "soak: request timed out");
    TEST_ASSERT_EQUAL(m->id, g_last_rsp_id);
    TEST_ASSERT_EQUAL(PB(OK), g_last_rsp_status);
}

static void pair_and_auth(void) {
    static PB(HostMsg) req;
    uint8_t cpriv[32], cpub[32];
    sec_x25519_keypair(cpriv, cpub);
    ca_random(client_id, 16);

    memset(&req, 0, sizeof req);
    req.which_body = PB(HostMsg_pair_start_tag);
    memcpy(req.body.pair_start.client_id.bytes, client_id, 16);
    req.body.pair_start.client_id.size = 16;
    memcpy(req.body.pair_start.client_pub.bytes, cpub, 32);
    req.body.pair_start.client_pub.size = 32;
    snprintf(req.body.pair_start.client_name, sizeof req.body.pair_start.client_name, "soak-client");
    call_req(&req, true);
    TEST_ASSERT_EQUAL(CA_OK, sec_pair_client(client_id, cpriv, cpub, g_last_rsp.body.pair.device_pub.bytes,
                                             g_last_rsp.body.pair.confirm.bytes, ltk));

    uint8_t cn[16], dn[16], proof[32];
    ca_random(cn, 16);
    memset(&req, 0, sizeof req);
    req.which_body = PB(HostMsg_auth_begin_tag);
    memcpy(req.body.auth_begin.client_id.bytes, client_id, 16);
    req.body.auth_begin.client_id.size = 16;
    memcpy(req.body.auth_begin.client_nonce.bytes, cn, 16);
    req.body.auth_begin.client_nonce.size = 16;
    call_req(&req, true);
    memcpy(dn, g_last_rsp.body.auth_challenge.device_nonce.bytes, 16);
    sec_auth_client(&cs, ltk, cn, dn, proof);

    memset(&req, 0, sizeof req);
    req.which_body = PB(HostMsg_auth_proof_tag);
    memcpy(req.body.auth_proof.mac.bytes, proof, 32);
    req.body.auth_proof.mac.size = 32;
    call_req(&req, true);
    TEST_ASSERT_EQUAL(CA_OK, sec_auth_client_check(&cs, ltk, g_last_rsp.body.auth_ok.mac.bytes,
                                                   g_last_rsp.body.auth_ok.mac.size));
}

void setUp(void) {
    test_clock_install(1000000);
    snprintf(datadir, sizeof datadir, "/tmp/ca-soak-test-%d", (int)getpid());
    char cmd[300];
    snprintf(cmd, sizeof cmd, "rm -rf %s", datadir);
    (void)system(cmd);
    g_records_rx = g_stream_frames = g_stream_drops = g_idstat_events = g_status_events = 0;
    next_id = 1;
    memset(&cs, 0, sizeof cs);
}

void tearDown(void) {
    if (svc && g_link) svc_link_close(svc, g_link);
    if (svc) svc_destroy(svc);
    if (eng) engine_destroy(eng);
    sim_world_deinit(&world);
    svc = NULL;
    g_link = NULL;
    eng = NULL;
    char cmd[300];
    snprintf(cmd, sizeof cmd, "rm -rf %s", datadir);
    (void)system(cmd);
    test_clock_uninstall();
}

static void test_soak_dual_bus_80pct_load(void) {
    uint64_t soak_sec = 2;
    const char *env = getenv("CA_SOAK_SECONDS");
    if (env && *env) {
        long v = strtol(env, NULL, 10);
        if (v > 0) soak_sec = (uint64_t)v;
    }

    TEST_ASSERT_EQUAL(CA_OK, sim_world_init(&world, "drive_cycle", g_test_now));
    sim_world_set_pin_cb(&world, pin_cb, NULL);

    /* Attach high-rate load generators on both CAN1 and CAN2 (500 kbps). */
    for (int b = 0; b < CA_BUS_COUNT; b++) {
        swnode_init(&load_node[b], &world.bus[b], b == 0 ? "load_v" : "load_t", NULL);
        load_node[b].node.nominal_bps = 500000;
        load_node[b].node.peers_ack = true;
        load_node[b].node.online = true;
    }

    engine_cfg_t c = {0};
    c.spi[0] = (mcp_spi_t){spi0, &world};
    c.spi[1] = (mcp_spi_t){spi1, &world};
    c.bus[0].nominal_bps = c.bus[1].nominal_bps = 500000;
    c.auto_pass = true;
    TEST_ASSERT_EQUAL(CA_OK, engine_create(&eng, &c));
    TEST_ASSERT_EQUAL(CA_OK, engine_set_mode(eng, ENG_MODE_PASS_THROUGH));

    host_platform_init(&hp, datadir, "host");
    svc = svc_create(eng, &hp.plat, &world);
    TEST_ASSERT_NOT_NULL(svc);
    g_link = svc_link_open(svc, CA_T_WS, link_send, NULL, 1u << 20);
    TEST_ASSERT_NOT_NULL(g_link);

    pair_and_auth();

    /* Subscribe to live frame stream and per-ID statistics. */
    static PB(HostMsg) sub;
    memset(&sub, 0, sizeof sub);
    sub.which_body = PB(HostMsg_subscribe_tag);
    sub.body.subscribe.frames = true;
    sub.body.subscribe.id_stats = true;
    call_req(&sub, false);

    /*
     * At 500 kbps, an 8-byte classic CAN frame is ~125 bits (~250 us).
     * Injecting 1 frame every 600 us on CAN1 and 1 frame every 600 us on CAN2
     * (offset by 300 us) plus vehicle broadcast traffic yields ~3,300+ fps
     * (~80% bus load) on both buses once bridged in PASS_THROUGH mode.
     */
    const uint64_t end_us = g_test_now + soak_sec * 1000000ull;
    uint64_t next_v = g_test_now;
    uint64_t next_t = g_test_now + 300;
    uint32_t seq_v = 0, seq_t = 0;

    while (g_test_now < end_us) {
        if (g_test_now >= next_v) {
            ca_frame_t f = {0};
            f.id = 0x100u + (seq_v & 0x1Fu);
            f.len = 8;
            ca_wr_u32le(f.data, seq_v++);
            load_node[CA_BUS_VEHICLE].now = g_test_now;
            (void)swnode_send(&load_node[CA_BUS_VEHICLE], &f);
            next_v += 600;
        }
        if (g_test_now >= next_t) {
            ca_frame_t f = {0};
            f.id = 0x500u + (seq_t & 0x1Fu);
            f.len = 8;
            ca_wr_u32le(f.data, seq_t++);
            load_node[CA_BUS_TOOL].now = g_test_now;
            (void)swnode_send(&load_node[CA_BUS_TOOL], &f);
            next_t += 600;
        }
        g_test_now += 200;
        sim_world_advance(&world, g_test_now);
        engine_poll(eng, g_test_now);
        if (g_test_now % 2000 == 0) svc_poll(svc, g_test_now);
    }

    /* Final drain */
    svc_poll(svc, g_test_now);

    eng_status_t st;
    engine_status(eng, &st);
    printf("soak(%lus): bus0 rx=%u tx=%u load=%.1f%% ovf=%u | bus1 rx=%u tx=%u load=%.1f%% ovf=%u | "
           "stream_frames=%llu drops=%llu ring_drop=%u idstat_evts=%llu\n",
           (unsigned long)soak_sec, st.bus[0].rx_total, st.bus[0].tx_total, st.bus[0].load_x10 / 10.0,
           st.bus[0].overflows, st.bus[1].rx_total, st.bus[1].tx_total, st.bus[1].load_x10 / 10.0,
           st.bus[1].overflows, (unsigned long long)g_stream_frames, (unsigned long long)g_stream_drops,
           st.frame_ring_dropped, (unsigned long long)g_idstat_events);

    TEST_ASSERT_TRUE(st.bus[0].up && st.bus[1].up);
    TEST_ASSERT_TRUE(st.bus[0].rx_total >= soak_sec * 1000u);
    TEST_ASSERT_TRUE(st.bus[1].rx_total >= soak_sec * 1000u);
    TEST_ASSERT_TRUE(st.bus[0].tx_total >= soak_sec * 1000u);
    TEST_ASSERT_TRUE(st.bus[1].tx_total >= soak_sec * 1000u);
    /* Verify sustained high load (>= 60% measured, targeting ~80%) on both buses */
    TEST_ASSERT_TRUE(st.bus[0].load_x10 >= 600u);
    TEST_ASSERT_TRUE(st.bus[1].load_x10 >= 600u);
    /* Streaming client received live frames and ID stats with bounded drops */
    TEST_ASSERT_TRUE(g_stream_frames >= soak_sec * 1000u);
    TEST_ASSERT_TRUE(g_idstat_events >= 1);
    TEST_ASSERT_EQUAL_UINT32(0, st.frame_ring_dropped);
    TEST_ASSERT_TRUE(g_stream_drops <= g_stream_frames / 10u);
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_soak_dual_bus_80pct_load);
    return UNITY_END();
}
