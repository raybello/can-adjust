/*
 * Protocol service: sessions, dispatch, streaming. See ca/service.h.
 */
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#include "ca/diag.h"
#include "ca/rtn.h"
#include "ca/service.h"
#include "canadjust.pb.h"
#include "mbedtls/sha256.h"
#include "pb_decode.h"
#include "pb_encode.h"

#define TAG "svc"
#define PB(x) canadjust_v1_##x
#define MAX_PENDING 16
#define BATCH_CAP 3600
#define BATCH_MAX_AGE_US 25000u
#define STATUS_PERIOD_US 1000000u
#define LOGQ_BYTES 8192

enum { K_NONE = 0, K_RAW, K_VIN, K_READINESS, K_DTC_OBD, K_DTC_UDS, K_CLEAR, K_SCAN, K_AUTOBAUD };

typedef struct {
    uint32_t len, count, seq, dropped;
    uint64_t base;
    uint64_t started;
    uint8_t buf[BATCH_CAP];
} batch_t;

struct svc_link {
    bool used;
    uint32_t id;
    ca_transport_t t;
    svc_send_fn send;
    void *tctx;
    uint32_t max_record;
    sec_session_t sess;
    bool sub_frames, sub_stats, sub_log, sub_learn;
    uint32_t bus_mask;
    uint32_t ids[32];
    int nids;
    uint32_t max_fps;
    uint32_t tokens;
    uint64_t last_refill;
    uint32_t stats_period_us;
    uint64_t next_stats;
    batch_t frames, learn;
    uint32_t send_fail;
};

typedef struct {
    bool used;
    uint64_t token;
    uint32_t link_id;
    uint32_t req_id;
    uint8_t kind;
    uint8_t aux;
} pending_t;

typedef struct {
    uint8_t level;
    char tag[16];
    char msg[192];
    uint64_t ts;
} logrec_t;

struct svc {
    engine_t *eng;
    ca_platform_t plat;
    sim_world_t *sim;
    ca_mutex_t *mu;
    svc_link_t links[SVC_MAX_LINKS];
    uint32_t next_link_id;
    sec_client_t clients[SEC_MAX_CLIENTS];
    uint64_t pairing_until;
    ca_profile_t profile;
    PB(HostMsg) * req;
    PB(DeviceMsg) * out;
    uint8_t *enc, *seal, *payload, *filebuf;
    size_t enc_cap;
    pending_t pend[MAX_PENDING];
    uint32_t token_seq;
    ca_msgq_t logq;
    bool in_log;
    char vin[18];
    uint64_t boot_us, now, next_status;
    char rule_labels[ENG_MAX_RULES][32];
    uint32_t stats_seq;
    uint64_t next_stats;
    bool stats_full;
    /* OTA */
    bool ota_active;
    uint32_t ota_size, ota_rx;
    uint8_t ota_sha[32];
    uint8_t ota_sig[72];
    size_t ota_sig_len;
    mbedtls_sha256_context ota_ctx;
    const char *ota_pem;
    /* routine upload & active owner */
    FILE *put_f;
    char put_path[192];
    uint32_t put_total, put_off;
    uint32_t rtn_link_id;
};

/* ================================================================ helpers */
static int status_of(int err) {
    switch (err) {
    case CA_OK: return PB(OK);
    case CA_ERR_INVALID: return PB(ERR_INVALID);
    case CA_ERR_STATE: return PB(ERR_STATE);
    case CA_ERR_BUSY: return PB(ERR_BUSY);
    case CA_ERR_NOT_FOUND: return PB(ERR_NOT_FOUND);
    case CA_ERR_NO_SPACE: return PB(ERR_NO_SPACE);
    case CA_ERR_AUTH: return PB(ERR_AUTH);
    case CA_ERR_NOT_PAIRING: return PB(ERR_NOT_PAIRING);
    case CA_ERR_TIMEOUT: return PB(ERR_TIMEOUT);
    case CA_ERR_UNSUPPORTED: return PB(ERR_UNSUPPORTED);
    case CA_ERR_BUS: return PB(ERR_BUS);
    case CA_ERR_NRC: return PB(ERR_NRC);
    case CA_ERR_IO: return PB(ERR_IO);
    default: return PB(ERR_UNKNOWN);
    }
}

static void kv_save_clients(svc_t *s) {
    if (s->plat.kv_set) s->plat.kv_set(s->plat.ctx, "clients", s->clients, sizeof s->clients);
}

static int nclients(const svc_t *s) {
    int n = 0;
    for (int i = 0; i < SEC_MAX_CLIENTS; i++) n += s->clients[i].used;
    return n;
}

static svc_link_t *link_by_id(svc_t *s, uint32_t id) {
    for (int i = 0; i < SVC_MAX_LINKS; i++)
        if (s->links[i].used && s->links[i].id == id) return &s->links[i];
    return NULL;
}

static bool authed(const svc_link_t *l) { return l->sess.state == SEC_OK; }

/* Encode s->out and send it on the link (sealed when the session is up). */
static int send_out(svc_t *s, svc_link_t *l, bool force_plain) {
    pb_ostream_t os = pb_ostream_from_buffer(s->enc + 1, s->enc_cap - 1);
    if (!pb_encode(&os, PB(DeviceMsg_fields), s->out)) {
        CA_LOGE(TAG, "encode failed: %s", PB_GET_ERROR(&os));
        return CA_ERR;
    }
    size_t n = os.bytes_written;
    const uint8_t *rec;
    size_t rlen;
    if (authed(l) && !force_plain) {
        int r = sec_seal(&l->sess, s->enc + 1, n, s->seal, s->enc_cap + SEC_OVERHEAD);
        if (r < 0) return r;
        rec = s->seal;
        rlen = (size_t)r;
    } else {
        s->enc[0] = SEC_REC_PLAIN;
        rec = s->enc;
        rlen = n + 1;
    }
    if (rlen > l->max_record) return CA_ERR_NO_SPACE;
    int r = l->send(l->tctx, rec, rlen);
    if (r) l->send_fail++;
    return r;
}

static PB(Response) * rsp_begin(svc_t *s, uint32_t id) {
    memset(s->out, 0, sizeof *s->out);
    s->out->which_m = PB(DeviceMsg_rsp_tag);
    s->out->m.rsp.id = id;
    return &s->out->m.rsp;
}

static PB(Event) * evt_begin(svc_t *s) {
    memset(s->out, 0, sizeof *s->out);
    s->out->which_m = PB(DeviceMsg_evt_tag);
    return &s->out->m.evt;
}

static void rsp_err(svc_t *s, svc_link_t *l, uint32_t id, int err, const char *msg) {
    PB(Response) *r = rsp_begin(s, id);
    r->status = (PB(Status))status_of(err);
    snprintf(r->error, sizeof r->error, "%s", msg ? msg : ca_err_str(err));
    send_out(s, l, false);
}

static void broadcast(svc_t *s) {
    for (int i = 0; i < SVC_MAX_LINKS; i++)
        if (s->links[i].used && authed(&s->links[i])) send_out(s, &s->links[i], false);
}

static uint64_t add_pending(svc_t *s, svc_link_t *l, uint32_t req_id, uint8_t kind, uint8_t aux) {
    for (int i = 0; i < MAX_PENDING; i++) {
        if (s->pend[i].used) continue;
        uint64_t tok = ((uint64_t)l->id << 32) | ++s->token_seq;
        s->pend[i] = (pending_t){true, tok, l->id, req_id, kind, aux};
        return tok;
    }
    return 0;
}

static pending_t *take_pending(svc_t *s, uint64_t tok) {
    for (int i = 0; i < MAX_PENDING; i++)
        if (s->pend[i].used && s->pend[i].token == tok) {
            s->pend[i].used = false;
            return &s->pend[i];
        }
    return NULL;
}

static bool vin_ok(const char *v) {
    size_t n = strlen(v);
    if (!n || n > 17) return false;
    for (size_t i = 0; i < n; i++)
        if (!((v[i] >= '0' && v[i] <= '9') || (v[i] >= 'A' && v[i] <= 'Z') || v[i] == '_')) return false;
    return true;
}

static void uuid_hex(const uint8_t *u, char out[33]) {
    for (int i = 0; i < 16; i++) snprintf(out + 2 * i, 3, "%02x", u[i]);
}

static int routine_path(svc_t *s, const char *vin, const uint8_t *uuid, size_t ulen, const char *ext, char *out, size_t cap) {
    if (ulen != 16) return CA_ERR_INVALID;
    const char *v = vin && vin[0] ? vin : "_ANY";
    if (!vin_ok(v) && strcmp(v, "_ANY")) return CA_ERR_INVALID;
    char h[33];
    uuid_hex(uuid, h);
    snprintf(out, cap, "%s/veh/%s/%s%s", s->plat.fs_root, v, h, ext);
    return CA_OK;
}

static void mkdirs(const char *path) {
    char tmp[192];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = 0;
            mkdir(tmp, 0755);
            *p = '/';
        }
    }
}

static long read_file(const char *path, uint8_t *buf, size_t cap) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    size_t n = fread(buf, 1, cap, f);
    fclose(f);
    return (long)n;
}

/* ================================================================ status */
static void fill_bus_cfg(PB(BusConfig) * o, int b, const eng_bus_cfg_t *c) {
    o->bus = (PB(Bus))b;
    o->nominal_bps = c->nominal_bps;
    o->data_bps = c->data_bps;
    o->fd = c->fd;
    o->auto_baud = c->auto_baud;
    o->termination = c->termination;
}

static void fill_status(svc_t *s, svc_link_t *l, PB(DeviceStatus) * d) {
    eng_status_t st;
    engine_status(s->eng, &st);
    d->mode = (PB(Mode))st.mode;
    d->buses_count = 2;
    for (int b = 0; b < 2; b++) {
        PB(BusStatus) *o = &d->buses[b];
        o->bus = (PB(Bus))b;
        o->has_config = true;
        fill_bus_cfg(&o->config, b, &st.bus[b].cfg);
        o->up = st.bus[b].up;
        o->active = st.bus[b].active;
        o->autobaud_running = st.bus[b].autobaud_running;
        o->state = st.bus[b].state;
        o->tec = st.bus[b].tec;
        o->rec = st.bus[b].rec;
        o->rx_total = st.bus[b].rx_total;
        o->tx_total = st.bus[b].tx_total;
        o->errors = st.bus[b].errors;
        o->overflows = st.bus[b].overflows;
        o->rx_fps = st.bus[b].rx_fps;
        o->tx_fps = st.bus[b].tx_fps;
        o->load_x10 = st.bus[b].load_x10;
        o->blocked_total = st.bus[b].blocked_total;
    }
    d->uptime_s = (uint32_t)((s->now - s->boot_us) / 1000000u);
    d->heap_free = s->plat.heap_free ? s->plat.heap_free(s->plat.ctx) : 0;
    d->psram_free = s->plat.psram_free ? s->plat.psram_free(s->plat.ctx) : 0;
    d->transport = l ? (PB(Transport))l->t : PB(TRANSPORT_NONE);
    ca_wifi_status_t ws = {0};
    if (s->plat.wifi_status) s->plat.wifi_status(s->plat.ctx, &ws);
    d->wifi_connected = ws.connected;
    snprintf(d->ip, sizeof d->ip, "%s", ws.ip);
    snprintf(d->ssid, sizeof d->ssid, "%s", ws.ssid);
    d->profile = (PB(Profile))s->profile;
    d->lat_p99_us = st.lat_p99_us;
    d->lat_max_us = st.lat_max_us;
    d->sim = s->sim != NULL;
    if (s->sim) snprintf(d->scenario, sizeof d->scenario, "%s", s->sim->scenario.name);
    int conn = 0;
    for (int i = 0; i < SVC_MAX_LINKS; i++) conn += s->links[i].used && authed(&s->links[i]);
    d->clients_connected = (uint32_t)conn;
    d->tool_active = st.tool_active;
    d->routine_active = st.routine_active;
    d->ids_tracked = st.ids_tracked;
    d->frames_dropped = st.frame_ring_dropped;
    snprintf(d->fw_version, sizeof d->fw_version, "%s", s->plat.fw_version);
    snprintf(d->vin, sizeof d->vin, "%s", s->vin);
    d->pairing_open = svc_pairing_open(s);
    if (s->plat.storage_info) s->plat.storage_info(s->plat.ctx, &d->storage_used, &d->storage_total);
}

int svc_status_line(svc_t *s, char *buf, size_t cap) {
    eng_status_t st;
    engine_status(s->eng, &st);
    return snprintf(buf, cap,
                    "mode=%s can1=%u/%u%s rx=%u/s load=%u.%u%% st=%u | can2=%u rx=%u/s st=%u | lat p99=%uus max=%uus | "
                    "ids=%u clients=%d pairing=%s",
                    engine_mode_str((eng_mode_t)st.mode), (unsigned)st.bus[0].cfg.nominal_bps, (unsigned)st.bus[0].cfg.data_bps,
                    st.bus[0].cfg.fd ? "fd" : "", (unsigned)st.bus[0].rx_fps, (unsigned)(st.bus[0].load_x10 / 10),
                    (unsigned)(st.bus[0].load_x10 % 10), st.bus[0].state, (unsigned)st.bus[1].cfg.nominal_bps,
                    (unsigned)st.bus[1].rx_fps, st.bus[1].state, (unsigned)st.lat_p99_us, (unsigned)st.lat_max_us,
                    (unsigned)st.ids_tracked, nclients(s), svc_pairing_open(s) ? "open" : "closed");
}

/* ================================================================ persistence */
typedef struct {
    uint32_t magic;
    eng_bus_cfg_t bus[2];
    bool auto_pass;
} saved_bus_t;

typedef struct {
    uint32_t magic;
    uint8_t def;
    uint8_t n;
    eng_rule_t rules[ENG_MAX_RULES];
    char labels[ENG_MAX_RULES][32];
} saved_rules_t;

static void save_bus(svc_t *s, bool auto_pass) {
    saved_bus_t b = {.magic = 0xCA0B0001u, .auto_pass = auto_pass};
    engine_get_bus_cfg(s->eng, 0, &b.bus[0]);
    engine_get_bus_cfg(s->eng, 1, &b.bus[1]);
    if (s->plat.kv_set) s->plat.kv_set(s->plat.ctx, "buscfg", &b, sizeof b);
}

static void save_rules(svc_t *s) {
    saved_rules_t *r = calloc(1, sizeof *r);
    if (!r) return;
    r->magic = 0xCA0B0002u;
    r->n = (uint8_t)engine_get_rules(s->eng, &r->def, r->rules, ENG_MAX_RULES);
    memcpy(r->labels, s->rule_labels, sizeof r->labels);
    if (s->plat.kv_set) s->plat.kv_set(s->plat.ctx, "rules", r, sizeof *r);
    free(r);
}

static void load_persisted(svc_t *s) {
    if (!s->plat.kv_get) return;
    size_t n = sizeof s->clients;
    if (s->plat.kv_get(s->plat.ctx, "clients", s->clients, &n) || n != sizeof s->clients) memset(s->clients, 0, sizeof s->clients);
    uint8_t p = 0;
    n = 1;
    if (!s->plat.kv_get(s->plat.ctx, "profile", &p, &n) && n == 1 && p <= CA_PROFILE_BT_ONLY) s->profile = (ca_profile_t)p;
    saved_bus_t b;
    n = sizeof b;
    if (!s->plat.kv_get(s->plat.ctx, "buscfg", &b, &n) && n == sizeof b && b.magic == 0xCA0B0001u) {
        engine_set_bus_cfg(s->eng, 0, &b.bus[0]);
        engine_set_bus_cfg(s->eng, 1, &b.bus[1]);
        engine_set_auto_pass(s->eng, b.auto_pass);
    }
    saved_rules_t *r = calloc(1, sizeof *r);
    if (r) {
        n = sizeof *r;
        if (!s->plat.kv_get(s->plat.ctx, "rules", r, &n) && n == sizeof *r && r->magic == 0xCA0B0002u) {
            engine_set_rules(s->eng, r->def, r->rules, r->n);
            memcpy(s->rule_labels, r->labels, sizeof s->rule_labels);
        }
        free(r);
    }
}

/* ================================================================ handlers */
static void h_hello(svc_t *s, svc_link_t *l, uint32_t id) {
    PB(Response) *r = rsp_begin(s, id);
    r->which_body = PB(Response_hello_tag);
    PB(HelloRsp) *h = &r->body.hello;
    h->protocol_version = SVC_PROTOCOL_VERSION;
    snprintf(h->fw_version, sizeof h->fw_version, "%s", s->plat.fw_version);
    snprintf(h->device_id, sizeof h->device_id, "%s", s->plat.device_id);
    snprintf(h->variant, sizeof h->variant, "%s", s->plat.variant);
    h->paired = nclients(s) > 0;
    h->pairing_open = svc_pairing_open(s);
    h->profile = (PB(Profile))s->profile;
    h->sim = s->sim != NULL;
    send_out(s, l, false);
}

static void h_pair(svc_t *s, svc_link_t *l, uint32_t id, const PB(PairStart) * p) {
    if (!svc_pairing_open(s)) return rsp_err(s, l, id, CA_ERR_NOT_PAIRING, "pairing closed: hold the button for 3 s");
    if (p->client_id.size != 16 || p->client_pub.size != 32) return rsp_err(s, l, id, CA_ERR_INVALID, NULL);
    PB(Response) *r = rsp_begin(s, id);
    r->which_body = PB(Response_pair_tag);
    uint8_t ltk[32];
    int e = sec_pair_device(p->client_id.bytes, p->client_pub.bytes, r->body.pair.device_pub.bytes,
                            r->body.pair.confirm.bytes, ltk);
    if (e) return rsp_err(s, l, id, e, "key agreement failed");
    r->body.pair.device_pub.size = 32;
    r->body.pair.confirm.size = 16;
    snprintf(r->body.pair.device_id, sizeof r->body.pair.device_id, "%s", s->plat.device_id);
    int slot = -1;
    for (int i = 0; i < SEC_MAX_CLIENTS; i++)
        if (s->clients[i].used && !memcmp(s->clients[i].client_id, p->client_id.bytes, 16)) slot = i;
    for (int i = 0; slot < 0 && i < SEC_MAX_CLIENTS; i++)
        if (!s->clients[i].used) slot = i;
    if (slot < 0) {
        memmove(&s->clients[0], &s->clients[1], sizeof(sec_client_t) * (SEC_MAX_CLIENTS - 1)); /* evict oldest */
        slot = SEC_MAX_CLIENTS - 1;
    }
    sec_client_t *c = &s->clients[slot];
    c->used = true;
    memcpy(c->client_id, p->client_id.bytes, 16);
    snprintf(c->name, sizeof c->name, "%s", p->client_name);
    memcpy(c->ltk, ltk, 32);
    memset(ltk, 0, sizeof ltk);
    kv_save_clients(s);
    if (s->pairing_until == UINT64_MAX) s->pairing_until = 0; /* first-boot window closes after first pairing */
    CA_LOGI(TAG, "paired client '%s'", c->name);
    send_out(s, l, true);
}

static void h_auth_begin(svc_t *s, svc_link_t *l, uint32_t id, const PB(AuthBegin) * a) {
    if (a->client_id.size != 16 || a->client_nonce.size != 16) return rsp_err(s, l, id, CA_ERR_INVALID, NULL);
    int c = -1;
    for (int i = 0; i < SEC_MAX_CLIENTS; i++)
        if (s->clients[i].used && !memcmp(s->clients[i].client_id, a->client_id.bytes, 16)) c = i;
    if (c < 0) return rsp_err(s, l, id, CA_ERR_AUTH, "unknown client: pair again");
    PB(Response) *r = rsp_begin(s, id);
    r->which_body = PB(Response_auth_challenge_tag);
    sec_auth_challenge(&l->sess, c, a->client_nonce.bytes, r->body.auth_challenge.device_nonce.bytes);
    r->body.auth_challenge.device_nonce.size = 16;
    send_out(s, l, true);
}

static void h_auth_proof(svc_t *s, svc_link_t *l, uint32_t id, const PB(AuthProof) * p) {
    if (l->sess.state != SEC_CHALLENGED || l->sess.client < 0 || l->sess.client >= SEC_MAX_CLIENTS)
        return rsp_err(s, l, id, CA_ERR_AUTH, NULL);
    PB(Response) *r = rsp_begin(s, id);
    r->which_body = PB(Response_auth_ok_tag);
    if (sec_auth_verify(&l->sess, s->clients[l->sess.client].ltk, p->mac.bytes, p->mac.size, r->body.auth_ok.mac.bytes))
        return rsp_err(s, l, id, CA_ERR_AUTH, "authentication failed");
    r->body.auth_ok.mac.size = 32;
    CA_LOGI(TAG, "link %u authenticated as '%s'", (unsigned)l->id, s->clients[l->sess.client].name);
    send_out(s, l, true); /* AuthOk is the last plain record */
}

static void h_status(svc_t *s, svc_link_t *l, uint32_t id) {
    PB(Response) *r = rsp_begin(s, id);
    r->which_body = PB(Response_status_rsp_tag);
    fill_status(s, l, &r->body.status_rsp);
    send_out(s, l, false);
}

static void h_ok(svc_t *s, svc_link_t *l, uint32_t id, int err) {
    if (err) return rsp_err(s, l, id, err, NULL);
    rsp_begin(s, id);
    send_out(s, l, false);
}

static void h_clients(svc_t *s, svc_link_t *l, uint32_t id) {
    PB(Response) *r = rsp_begin(s, id);
    r->which_body = PB(Response_clients_tag);
    for (int i = 0; i < SEC_MAX_CLIENTS; i++) {
        if (!s->clients[i].used) continue;
        PB(ClientInfo) *c = &r->body.clients.clients[r->body.clients.clients_count++];
        memcpy(c->client_id.bytes, s->clients[i].client_id, 16);
        c->client_id.size = 16;
        snprintf(c->name, sizeof c->name, "%s", s->clients[i].name);
        for (int k = 0; k < SVC_MAX_LINKS; k++)
            if (s->links[k].used && authed(&s->links[k]) && s->links[k].sess.client == i) c->connected = true;
    }
    send_out(s, l, false);
}

static void h_revoke(svc_t *s, svc_link_t *l, uint32_t id, const PB(RevokeClient) * rc) {
    int found = 0;
    for (int i = 0; i < SEC_MAX_CLIENTS; i++) {
        if (!s->clients[i].used || rc->client_id.size != 16 || memcmp(s->clients[i].client_id, rc->client_id.bytes, 16)) continue;
        memset(&s->clients[i], 0, sizeof s->clients[i]);
        found = 1;
        for (int k = 0; k < SVC_MAX_LINKS; k++)
            if (s->links[k].used && s->links[k].sess.client == i) memset(&s->links[k].sess, 0, sizeof s->links[k].sess);
    }
    kv_save_clients(s);
    h_ok(s, l, id, found ? CA_OK : CA_ERR_NOT_FOUND);
}

static void h_wifi_list(svc_t *s, svc_link_t *l, uint32_t id, bool scan) {
    if (s->profile == CA_PROFILE_BT_ONLY) return rsp_err(s, l, id, CA_ERR_STATE, "Bluetooth-only profile: Wi-Fi disabled");
    ca_wifi_net_t nets[20];
    int n = scan ? (s->plat.wifi_scan ? s->plat.wifi_scan(s->plat.ctx, nets, 20) : CA_ERR_UNSUPPORTED)
                 : (s->plat.wifi_list ? s->plat.wifi_list(s->plat.ctx, nets, 5) : 0);
    if (n < 0) return rsp_err(s, l, id, n, NULL);
    PB(Response) *r = rsp_begin(s, id);
    r->which_body = PB(Response_wifi_nets_tag);
    for (int i = 0; i < n && i < (scan ? 20 : 5); i++) {
        PB(WifiNet) *w = &r->body.wifi_nets.nets[r->body.wifi_nets.nets_count++];
        snprintf(w->ssid, sizeof w->ssid, "%s", nets[i].ssid);
        w->rssi = nets[i].rssi;
        w->secure = nets[i].secure;
        w->priority = nets[i].priority;
    }
    send_out(s, l, false);
}

static void h_bus_cfg(svc_t *s, svc_link_t *l, uint32_t id) {
    PB(Response) *r = rsp_begin(s, id);
    r->which_body = PB(Response_bus_configs_tag);
    for (int b = 0; b < 2; b++) {
        eng_bus_cfg_t c;
        engine_get_bus_cfg(s->eng, b, &c);
        fill_bus_cfg(&r->body.bus_configs.buses[b], b, &c);
    }
    r->body.bus_configs.buses_count = 2;
    size_t n = sizeof(saved_bus_t);
    saved_bus_t sb;
    r->body.bus_configs.auto_pass = s->plat.kv_get && !s->plat.kv_get(s->plat.ctx, "buscfg", &sb, &n) ? sb.auto_pass : true;
    send_out(s, l, false);
}

static void h_set_bus(svc_t *s, svc_link_t *l, uint32_t id, const PB(SetBusConfig) * c) {
    int err = CA_OK;
    if (c->has_config) {
        eng_bus_cfg_t e = {c->config.nominal_bps, c->config.data_bps, c->config.fd, c->config.auto_baud, c->config.termination};
        err = engine_set_bus_cfg(s->eng, (int)c->config.bus, &e);
    }
    bool ap = true;
    size_t n = sizeof(saved_bus_t);
    saved_bus_t sb;
    if (s->plat.kv_get && !s->plat.kv_get(s->plat.ctx, "buscfg", &sb, &n) && sb.magic == 0xCA0B0001u) ap = sb.auto_pass;
    if (c->set_auto_pass) {
        ap = c->auto_pass;
        engine_set_auto_pass(s->eng, ap);
    }
    if (!err) save_bus(s, ap);
    h_ok(s, l, id, err);
}

static void h_rules(svc_t *s, svc_link_t *l, uint32_t id) {
    static eng_rule_t rules[ENG_MAX_RULES];
    uint8_t def;
    int n = engine_get_rules(s->eng, &def, rules, ENG_MAX_RULES);
    PB(Response) *r = rsp_begin(s, id);
    r->which_body = PB(Response_rules_tag);
    PB(RuleSet) *o = &r->body.rules;
    o->default_action = (PB(RuleAction))def;
    for (int i = 0; i < n; i++) {
        PB(Rule) *x = &o->rules[o->rules_count++];
        x->id = rules[i].id;
        x->dir = (PB(RuleDir))rules[i].dir;
        x->action = (PB(RuleAction))rules[i].action;
        x->enabled = rules[i].enabled;
        x->ext = rules[i].ext;
        x->can_id = rules[i].can_id;
        x->mask = rules[i].mask;
        x->match_payload = rules[i].match_payload;
        x->isotp_offset = rules[i].isotp_offset;
        x->payload_offset = rules[i].payload_offset;
        x->payload_value = rules[i].payload_value;
        x->payload_mask = rules[i].payload_mask;
        x->hits = rules[i].hits;
        snprintf(x->label, sizeof x->label, "%s", s->rule_labels[i]);
    }
    send_out(s, l, false);
}

static void h_set_rules(svc_t *s, svc_link_t *l, uint32_t id, const PB(RuleSet) * rs) {
    static eng_rule_t rules[ENG_MAX_RULES];
    memset(rules, 0, sizeof rules);
    for (pb_size_t i = 0; i < rs->rules_count; i++) {
        const PB(Rule) *x = &rs->rules[i];
        if (x->payload_offset > 63 || x->payload_value > 255 || x->payload_mask > 255) return rsp_err(s, l, id, CA_ERR_INVALID, "payload byte out of range");
        rules[i] = (eng_rule_t){x->id, (uint8_t)x->dir, (uint8_t)x->action, x->enabled, x->ext, x->can_id, x->mask, x->match_payload,
                                x->isotp_offset, (uint8_t)x->payload_offset, (uint8_t)x->payload_value, (uint8_t)x->payload_mask, 0};
        snprintf(s->rule_labels[i], sizeof s->rule_labels[i], "%s", x->label);
    }
    int err = engine_set_rules(s->eng, (uint8_t)rs->default_action, rules, (int)rs->rules_count);
    if (!err) save_rules(s);
    h_ok(s, l, id, err);
}

static void h_subscribe(svc_t *s, svc_link_t *l, uint32_t id, const PB(Subscribe) * sub) {
    l->sub_frames = sub->frames;
    l->sub_stats = sub->id_stats;
    l->sub_log = sub->device_log;
    l->sub_learn = sub->learn;
    l->bus_mask = sub->has_filter ? sub->filter.bus_mask : 0;
    l->nids = sub->has_filter ? (int)sub->filter.ids_count : 0;
    for (int i = 0; i < l->nids; i++) l->ids[i] = sub->filter.ids[i];
    l->max_fps = sub->has_filter ? sub->filter.max_fps : 0;
    if (!l->max_fps && l->t == CA_T_BLE) l->max_fps = 1500; /* protect the BLE link */
    l->tokens = l->max_fps;
    l->last_refill = s->now;
    uint32_t hz = sub->stats_hz ? sub->stats_hz : 10;
    if (hz > 50) hz = 50;
    l->stats_period_us = 1000000u / hz;
    l->next_stats = s->now;
    if (l->sub_stats) s->stats_full = true;
    l->frames.len = l->frames.count = 0;
    l->learn.len = l->learn.count = 0;
    h_ok(s, l, id, CA_OK);
}

/* ---- diagnostics */
static int submit(svc_t *s, svc_link_t *l, uint32_t id, uint8_t kind, uint8_t aux, uint8_t type, bool ext, uint32_t tx,
                  uint32_t rx, const uint8_t *d, uint32_t n, uint32_t timeout_ms) {
    static eng_job_t j;
    memset(&j, 0, sizeof j);
    j.type = type;
    j.ext = ext;
    j.tx_id = tx;
    j.rx_id = rx ? rx : (tx ? diag_resp_for_req(tx, ext) : 0);
    j.timeout_ms = (uint16_t)(timeout_ms > 60000 ? 60000 : timeout_ms);
    j.include_29bit = aux != 0;
    j.len = (uint16_t)n;
    if (n) memcpy(j.data, d, n);
    j.token = add_pending(s, l, id, kind, aux);
    if (!j.token) return CA_ERR_BUSY;
    int r = engine_submit_job(s->eng, &j);
    if (r) take_pending(s, j.token);
    return r;
}

static void h_diag(svc_t *s, svc_link_t *l, PB(HostMsg) * m) {
    int r = CA_OK;
    uint32_t id = m->id;
    switch (m->which_body) {
    case PB(HostMsg_raw_request_tag): {
        PB(RawRequest) *q = &m->body.raw_request;
        r = submit(s, l, id, K_RAW, 0, q->functional ? ENG_JOB_FUNC : ENG_JOB_PHYS, q->ext, q->tx_id, q->rx_id, q->data.bytes,
                   q->data.size, q->timeout_ms);
        break;
    }
    case PB(HostMsg_scan_modules_tag): {
        r = submit(s, l, id, K_SCAN, m->body.scan_modules.include_29bit, ENG_JOB_SCAN, false, 0, 0, NULL, 0, 0);
        break;
    }
    case PB(HostMsg_read_vin_tag): {
        uint8_t q[2] = {0x09, 0x02};
        r = submit(s, l, id, K_VIN, 0, ENG_JOB_FUNC, false, 0, 0, q, 2, 0);
        break;
    }
    case PB(HostMsg_read_readiness_tag): {
        uint8_t q[2] = {0x01, 0x01};
        r = submit(s, l, id, K_READINESS, 0, ENG_JOB_FUNC, false, 0, 0, q, 2, 0);
        break;
    }
    case PB(HostMsg_read_dtc_tag): {
        PB(ReadDtc) *q = &m->body.read_dtc;
        if (!q->tx_id) {
            static const uint8_t svc[3] = {0x03, 0x07, 0x0A};
            uint8_t b = svc[q->kind > 2 ? 0 : q->kind];
            r = submit(s, l, id, K_DTC_OBD, 0, ENG_JOB_FUNC, q->ext, 0, 0, &b, 1, 0);
        } else {
            uint8_t mask = q->kind == 1 ? 0x04 : q->kind == 2 ? 0x08 : 0xFF;
            uint8_t b[3] = {0x19, 0x02, mask};
            r = submit(s, l, id, K_DTC_UDS, 0, ENG_JOB_PHYS, q->ext, q->tx_id, q->rx_id, b, 3, 0);
        }
        break;
    }
    case PB(HostMsg_clear_dtc_tag): {
        PB(ClearDtc) *q = &m->body.clear_dtc;
        if (!q->tx_id) {
            uint8_t b = 0x04;
            r = submit(s, l, id, K_CLEAR, 0, ENG_JOB_FUNC, q->ext, 0, 0, &b, 1, 0);
        } else {
            uint8_t b[4] = {0x14, 0xFF, 0xFF, 0xFF};
            r = submit(s, l, id, K_CLEAR, 0, ENG_JOB_PHYS, q->ext, q->tx_id, q->rx_id, b, 4, 0);
        }
        break;
    }
    case PB(HostMsg_poll_pids_tag): {
        PB(PollPids) *q = &m->body.poll_pids;
        r = engine_pid_poll(s->eng, q->tx_id, q->ext, q->pids.bytes, (int)q->pids.size, q->interval_ms);
        return h_ok(s, l, id, r);
    }
    default: r = CA_ERR_UNSUPPORTED;
    }
    if (r) rsp_err(s, l, id, r, r == CA_ERR_BUSY ? "busy: a scan tool is active or a routine is running" : NULL);
}

/* ---- routines */
static void h_list_vehicles(svc_t *s, svc_link_t *l, uint32_t id) {
    char dir[160];
    snprintf(dir, sizeof dir, "%s/veh", s->plat.fs_root);
    PB(Response) *r = rsp_begin(s, id);
    r->which_body = PB(Response_vehicles_tag);
    DIR *d = opendir(dir);
    struct dirent *de;
    while (d && (de = readdir(d)) && r->body.vehicles.vehicles_count < 16) {
        if (de->d_name[0] == '.') continue;
        PB(VehicleInfo) *v = &r->body.vehicles.vehicles[r->body.vehicles.vehicles_count];
        snprintf(v->vin, sizeof v->vin, "%s", de->d_name);
        char sub[200];
        snprintf(sub, sizeof sub, "%s/%s", dir, de->d_name);
        DIR *d2 = opendir(sub);
        struct dirent *e2;
        while (d2 && (e2 = readdir(d2)))
            if (strstr(e2->d_name, ".rtn")) v->routines++;
        if (d2) closedir(d2);
        r->body.vehicles.vehicles_count++;
    }
    if (d) closedir(d);
    send_out(s, l, false);
}

static void h_list_routines(svc_t *s, svc_link_t *l, uint32_t id, const char *vin) {
    char dir[160];
    const char *v = vin[0] ? vin : "_ANY";
    if (!vin_ok(v) && strcmp(v, "_ANY")) return rsp_err(s, l, id, CA_ERR_INVALID, "bad VIN");
    snprintf(dir, sizeof dir, "%s/veh/%s", s->plat.fs_root, v);
    PB(Response) *r = rsp_begin(s, id);
    r->which_body = PB(Response_routines_tag);
    DIR *d = opendir(dir);
    struct dirent *de;
    while (d && (de = readdir(d)) && r->body.routines.routines_count < 32) {
        if (!strstr(de->d_name, ".rtn")) continue;
        char path[220];
        snprintf(path, sizeof path, "%s/%s", dir, de->d_name);
        long n = read_file(path, s->filebuf, RTN_MAX_IMAGE);
        rtn_info_t info;
        if (n <= 0 || rtn_validate(s->filebuf, (uint32_t)n, &info)) continue;
        PB(RoutineInfo) *o = &r->body.routines.routines[r->body.routines.routines_count++];
        memcpy(o->uuid.bytes, info.uuid, 16);
        o->uuid.size = 16;
        rtn_pool_str(s->filebuf, &info, info.name_ref, o->name, sizeof o->name);
        o->system = info.system;
        o->flags = info.flags;
        o->size = (uint32_t)n;
        snprintf(o->vin, sizeof o->vin, "%s", v);
    }
    if (d) closedir(d);
    send_out(s, l, false);
}

static void h_put_routine(svc_t *s, svc_link_t *l, uint32_t id, const PB(PutRoutine) * p) {
    if (p->total == 0 || p->total > RTN_MAX_IMAGE) return rsp_err(s, l, id, CA_ERR_INVALID, "bad size");
    char path[192];
    if (routine_path(s, p->vin, p->uuid.bytes, p->uuid.size, ".part", path, sizeof path)) return rsp_err(s, l, id, CA_ERR_INVALID, "bad VIN or uuid");
    if (p->offset == 0) {
        if (s->put_f) fclose(s->put_f);
        mkdirs(path);
        s->put_f = fopen(path, "wb");
        if (!s->put_f) return rsp_err(s, l, id, CA_ERR_IO, "cannot create file");
        snprintf(s->put_path, sizeof s->put_path, "%s", path);
        s->put_total = p->total;
        s->put_off = 0;
    }
    if (!s->put_f || strcmp(path, s->put_path) || p->offset != s->put_off || p->offset + p->chunk.size > s->put_total)
        return rsp_err(s, l, id, CA_ERR_STATE, "out-of-order chunk");
    if (fwrite(p->chunk.bytes, 1, p->chunk.size, s->put_f) != p->chunk.size) return rsp_err(s, l, id, CA_ERR_NO_SPACE, "storage full");
    s->put_off += p->chunk.size;
    if (s->put_off < s->put_total) return h_ok(s, l, id, CA_OK);
    fclose(s->put_f);
    s->put_f = NULL;
    long n = read_file(path, s->filebuf, RTN_MAX_IMAGE);
    rtn_info_t info;
    if (n != (long)s->put_total || rtn_validate(s->filebuf, (uint32_t)n, &info) || memcmp(info.uuid, p->uuid.bytes, 16)) {
        remove(path);
        return rsp_err(s, l, id, CA_ERR_INVALID, "routine image failed validation");
    }
    char fin[192];
    routine_path(s, p->vin, p->uuid.bytes, 16, ".rtn", fin, sizeof fin);
    remove(fin);
    if (rename(path, fin)) return rsp_err(s, l, id, CA_ERR_IO, "rename failed");
    CA_LOGI(TAG, "stored routine %s (%ld bytes)", fin, n);
    h_ok(s, l, id, CA_OK);
}

static void h_get_routine(svc_t *s, svc_link_t *l, uint32_t id, const PB(GetRoutine) * g) {
    char path[192];
    if (routine_path(s, g->vin, g->uuid.bytes, g->uuid.size, ".rtn", path, sizeof path)) return rsp_err(s, l, id, CA_ERR_INVALID, NULL);
    long n = read_file(path, s->filebuf, RTN_MAX_IMAGE);
    if (n < 0) return rsp_err(s, l, id, CA_ERR_NOT_FOUND, NULL);
    if ((long)g->offset > n) return rsp_err(s, l, id, CA_ERR_INVALID, NULL);
    PB(Response) *r = rsp_begin(s, id);
    r->which_body = PB(Response_routine_chunk_tag);
    uint32_t k = (uint32_t)CA_MIN((long)sizeof r->body.routine_chunk.chunk.bytes, n - (long)g->offset);
    r->body.routine_chunk.offset = g->offset;
    r->body.routine_chunk.total = (uint32_t)n;
    memcpy(r->body.routine_chunk.chunk.bytes, s->filebuf + g->offset, k);
    r->body.routine_chunk.chunk.size = (pb_size_t)k;
    send_out(s, l, false);
}

static void h_delete_routine(svc_t *s, svc_link_t *l, uint32_t id, const PB(DeleteRoutine) * d) {
    char path[192];
    if (routine_path(s, d->vin, d->uuid.bytes, d->uuid.size, ".rtn", path, sizeof path)) return rsp_err(s, l, id, CA_ERR_INVALID, NULL);
    if (remove(path)) return rsp_err(s, l, id, CA_ERR_NOT_FOUND, NULL);
    char *slash = strrchr(path, '/');
    if (slash) {
        *slash = 0;
        rmdir(path); /* fails harmlessly when not empty */
    }
    h_ok(s, l, id, CA_OK);
}

static void h_run_routine(svc_t *s, svc_link_t *l, uint32_t id, const PB(RunRoutine) * q) {
    char path[192];
    if (routine_path(s, q->vin, q->uuid.bytes, q->uuid.size, ".rtn", path, sizeof path)) return rsp_err(s, l, id, CA_ERR_INVALID, NULL);
    long n = read_file(path, s->filebuf, RTN_MAX_IMAGE);
    if (n <= 0) return rsp_err(s, l, id, CA_ERR_NOT_FOUND, NULL);
    const char *vin = q->skip_vin_check ? NULL : (s->vin[0] ? s->vin : NULL);
    int r = engine_routine_start(s->eng, s->filebuf, (uint32_t)n, vin, ((uint64_t)l->id << 32) | id);
    const char *why = r == CA_ERR_STATE ? "routine was recorded on a different vehicle (VIN mismatch)"
                      : r == CA_ERR_BUSY ? "busy: disconnect the scan tool or wait for the current job" : NULL;
    if (r) return rsp_err(s, l, id, r, why);
    s->rtn_link_id = l->id;
    h_ok(s, l, id, CA_OK);
}

static void h_learn_fetch(svc_t *s, svc_link_t *l, uint32_t id, uint32_t max) {
    PB(Response) *r = rsp_begin(s, id);
    r->which_body = PB(Response_learn_frames_tag);
    PB(FrameBatch) *b = &r->body.learn_frames;
    b->learn = true;
    ca_ring_t *ring = engine_learn(s->eng);
    ca_frame_t f;
    uint32_t o = 0;
    bool first = true;
    if (!max) max = 200;
    while (b->count < max) {
        const ca_frame_t *pf = ca_ring_peek(ring);
        if (!pf || o + 10u + pf->len > sizeof b->records.bytes) break;
        f = *pf;
        if (first) {
            b->base_ts_us = f.ts_us;
            first = false;
        }
        if (f.ts_us - b->base_ts_us > 0xFFFFFF) break;
        uint8_t *p = b->records.bytes + o;
        p[0] = f.flags;
        p[1] = f.bus;
        ca_wr_u32le(p + 2, f.id);
        p[6] = f.len;
        uint32_t off = (uint32_t)(f.ts_us - b->base_ts_us);
        p[7] = (uint8_t)off;
        p[8] = (uint8_t)(off >> 8);
        p[9] = (uint8_t)(off >> 16);
        memcpy(p + 10, f.data, f.len);
        o += 10u + f.len;
        b->count++;
        ca_ring_drop_one(ring);
    }
    b->records.size = (pb_size_t)o;
    b->dropped = ca_ring_take_dropped(ring);
    send_out(s, l, false);
}

/* ---- OTA */
static void h_ota_begin(svc_t *s, svc_link_t *l, uint32_t id, const PB(OtaBegin) * b) {
    if (!s->plat.ota_begin) return rsp_err(s, l, id, CA_ERR_UNSUPPORTED, NULL);
    if (b->sha256.size != 32 || b->signature.size < 8) return rsp_err(s, l, id, CA_ERR_INVALID, "sha256 and signature required");
    if (s->ota_active && s->plat.ota_finish) s->plat.ota_finish(s->plat.ctx, false);
    int r = s->plat.ota_begin(s->plat.ctx, b->size);
    if (r) return rsp_err(s, l, id, r, "image too large or no OTA partition");
    s->ota_active = true;
    s->ota_size = b->size;
    s->ota_rx = 0;
    memcpy(s->ota_sha, b->sha256.bytes, 32);
    memcpy(s->ota_sig, b->signature.bytes, b->signature.size);
    s->ota_sig_len = b->signature.size;
    mbedtls_sha256_init(&s->ota_ctx);
    mbedtls_sha256_starts(&s->ota_ctx, 0);
    CA_LOGI(TAG, "OTA begin: %u bytes, version %s", (unsigned)b->size, b->version);
    h_ok(s, l, id, CA_OK);
}

static void h_ota_chunk(svc_t *s, svc_link_t *l, uint32_t id, const PB(OtaChunk) * c) {
    if (!s->ota_active) return rsp_err(s, l, id, CA_ERR_STATE, NULL);
    if (c->offset != s->ota_rx || s->ota_rx + c->data.size > s->ota_size) return rsp_err(s, l, id, CA_ERR_STATE, "offset mismatch");
    int r = s->plat.ota_write(s->plat.ctx, c->offset, c->data.bytes, c->data.size);
    if (r) return rsp_err(s, l, id, r, "flash write failed");
    mbedtls_sha256_update(&s->ota_ctx, c->data.bytes, c->data.size);
    s->ota_rx += c->data.size;
    h_ok(s, l, id, CA_OK);
}

static void h_ota_end(svc_t *s, svc_link_t *l, uint32_t id) {
    if (!s->ota_active || s->ota_rx != s->ota_size) return rsp_err(s, l, id, CA_ERR_STATE, "image incomplete");
    uint8_t sha[32];
    mbedtls_sha256_finish(&s->ota_ctx, sha);
    mbedtls_sha256_free(&s->ota_ctx);
    s->ota_active = false;
    if (memcmp(sha, s->ota_sha, 32)) {
        s->plat.ota_finish(s->plat.ctx, false);
        return rsp_err(s, l, id, CA_ERR_INVALID, "SHA-256 mismatch");
    }
    if (sec_ecdsa_p256_verify(s->ota_pem, sha, s->ota_sig, s->ota_sig_len)) {
        s->plat.ota_finish(s->plat.ctx, false);
        CA_LOGW(TAG, "OTA rejected: bad signature");
        return rsp_err(s, l, id, CA_ERR_AUTH, "firmware signature invalid");
    }
    int r = s->plat.ota_finish(s->plat.ctx, true);
    if (r) return rsp_err(s, l, id, r, "could not activate image");
    PB(Response) *o = rsp_begin(s, id);
    o->which_body = PB(Response_ota_tag);
    o->body.ota.state = 3;
    o->body.ota.progress = 100;
    snprintf(o->body.ota.msg, sizeof o->body.ota.msg, "verified; rebooting");
    send_out(s, l, false);
    CA_LOGI(TAG, "OTA verified, rebooting");
    if (s->plat.reboot) s->plat.reboot(s->plat.ctx, 1500);
}

/* ---- sim */
static sim_tool_script_t script_by_name(const char *n) {
    for (int i = SIM_TOOL_READ_DTCS; i <= SIM_TOOL_OIL_RESET; i++)
        if (!strcmp(n, sim_tool_script_name((sim_tool_script_t)i))) return (sim_tool_script_t)i;
    return SIM_TOOL_NONE;
}

static void h_sim(svc_t *s, svc_link_t *l, uint32_t id, const PB(SimControl) * c) {
    if (!s->sim) return rsp_err(s, l, id, CA_ERR_UNSUPPORTED, "not a simulator build");
    int r = CA_OK;
    if (c->scenario[0]) r = sim_world_set_scenario(s->sim, c->scenario);
    if (!r && c->fault[0]) r = sim_world_fault(s->sim, c->fault);
    if (!r && c->tool_script[0]) {
        sim_tool_script_t t = script_by_name(c->tool_script);
        if (t == SIM_TOOL_NONE) r = CA_ERR_INVALID;
        else sim_world_tool_start(s->sim, t, 500);
    }
    if (r) return rsp_err(s, l, id, r, NULL);
    PB(Response) *o = rsp_begin(s, id);
    o->which_body = PB(Response_sim_tag);
    sim_world_status(s->sim, o->body.sim.status, sizeof o->body.sim.status);
    size_t n;
    const sim_scenario_t *list = sim_scenario_list(&n);
    for (size_t i = 0; i < n && i < 16; i++)
        snprintf(o->body.sim.scenarios[o->body.sim.scenarios_count++], 24, "%s", list[i].name);
    send_out(s, l, false);
}

/* ================================================================ dispatch */
static void dispatch(svc_t *s, svc_link_t *l, PB(HostMsg) * m) {
    uint32_t id = m->id;
    switch (m->which_body) {
    case PB(HostMsg_hello_tag): return h_hello(s, l, id);
    case PB(HostMsg_pair_start_tag): return h_pair(s, l, id, &m->body.pair_start);
    case PB(HostMsg_auth_begin_tag): return h_auth_begin(s, l, id, &m->body.auth_begin);
    case PB(HostMsg_auth_proof_tag): return h_auth_proof(s, l, id, &m->body.auth_proof);
    default: break;
    }
    if (!authed(l)) return rsp_err(s, l, id, CA_ERR_AUTH, "authenticate first");
    switch (m->which_body) {
    case PB(HostMsg_get_status_tag): return h_status(s, l, id);
    case PB(HostMsg_set_time_tag):
        if (s->plat.set_time) s->plat.set_time(s->plat.ctx, m->body.set_time.unix_ms);
        return h_ok(s, l, id, CA_OK);
    case PB(HostMsg_reboot_tag):
        h_ok(s, l, id, CA_OK);
        if (s->plat.reboot) s->plat.reboot(s->plat.ctx, 500);
        return;
    case PB(HostMsg_factory_reset_tag):
        if (s->plat.kv_erase_all) s->plat.kv_erase_all(s->plat.ctx);
        memset(s->clients, 0, sizeof s->clients);
        h_ok(s, l, id, CA_OK);
        if (s->plat.reboot) s->plat.reboot(s->plat.ctx, 500);
        return;
    case PB(HostMsg_open_pairing_tag):
        svc_open_pairing(s, m->body.open_pairing.seconds ? m->body.open_pairing.seconds : 120);
        return h_ok(s, l, id, CA_OK);
    case PB(HostMsg_list_clients_tag): return h_clients(s, l, id);
    case PB(HostMsg_revoke_client_tag): return h_revoke(s, l, id, &m->body.revoke_client);
    case PB(HostMsg_set_profile_tag): {
        uint8_t p = (uint8_t)m->body.set_profile.profile;
        if (p > CA_PROFILE_BT_ONLY) return h_ok(s, l, id, CA_ERR_INVALID);
        s->profile = (ca_profile_t)p;
        if (s->plat.kv_set) s->plat.kv_set(s->plat.ctx, "profile", &p, 1);
        if (s->plat.set_profile) s->plat.set_profile(s->plat.ctx, s->profile);
        return h_ok(s, l, id, CA_OK);
    }
    case PB(HostMsg_scan_wifi_tag): return h_wifi_list(s, l, id, true);
    case PB(HostMsg_list_wifi_tag): return h_wifi_list(s, l, id, false);
    case PB(HostMsg_add_wifi_tag): {
        PB(AddWifi) *w = &m->body.add_wifi;
        if (s->profile == CA_PROFILE_BT_ONLY) return rsp_err(s, l, id, CA_ERR_STATE, "Bluetooth-only profile: Wi-Fi disabled");
        if (!w->ssid[0]) return h_ok(s, l, id, CA_ERR_INVALID);
        int r = s->plat.wifi_add ? s->plat.wifi_add(s->plat.ctx, w->ssid, w->psk, (uint8_t)w->priority) : CA_ERR_UNSUPPORTED;
        memset(w->psk, 0, sizeof w->psk);
        return h_ok(s, l, id, r);
    }
    case PB(HostMsg_forget_wifi_tag):
        return h_ok(s, l, id, s->plat.wifi_forget ? s->plat.wifi_forget(s->plat.ctx, m->body.forget_wifi.ssid) : CA_ERR_UNSUPPORTED);
    case PB(HostMsg_get_bus_config_tag): return h_bus_cfg(s, l, id);
    case PB(HostMsg_set_bus_config_tag): return h_set_bus(s, l, id, &m->body.set_bus_config);
    case PB(HostMsg_auto_baud_tag): {
        uint64_t tok = add_pending(s, l, id, K_AUTOBAUD, 0);
        int r = tok ? engine_autobaud(s->eng, (int)m->body.auto_baud.bus, tok) : CA_ERR_BUSY;
        if (r) {
            take_pending(s, tok);
            rsp_err(s, l, id, r, NULL);
        }
        return;
    }
    case PB(HostMsg_set_mode_tag): return h_ok(s, l, id, engine_set_mode(s->eng, (eng_mode_t)m->body.set_mode.mode));
    case PB(HostMsg_get_rules_tag): return h_rules(s, l, id);
    case PB(HostMsg_set_rules_tag): return h_set_rules(s, l, id, &m->body.set_rules);
    case PB(HostMsg_subscribe_tag): return h_subscribe(s, l, id, &m->body.subscribe);
    case PB(HostMsg_raw_request_tag):
    case PB(HostMsg_scan_modules_tag):
    case PB(HostMsg_read_vin_tag):
    case PB(HostMsg_read_readiness_tag):
    case PB(HostMsg_read_dtc_tag):
    case PB(HostMsg_clear_dtc_tag):
    case PB(HostMsg_poll_pids_tag): return h_diag(s, l, m);
    case PB(HostMsg_list_vehicles_tag): return h_list_vehicles(s, l, id);
    case PB(HostMsg_list_routines_tag): return h_list_routines(s, l, id, m->body.list_routines.vin);
    case PB(HostMsg_put_routine_tag): return h_put_routine(s, l, id, &m->body.put_routine);
    case PB(HostMsg_get_routine_tag): return h_get_routine(s, l, id, &m->body.get_routine);
    case PB(HostMsg_delete_routine_tag): return h_delete_routine(s, l, id, &m->body.delete_routine);
    case PB(HostMsg_run_routine_tag): return h_run_routine(s, l, id, &m->body.run_routine);
    case PB(HostMsg_routine_input_tag): return h_ok(s, l, id, engine_routine_input(s->eng, m->body.routine_input.choice));
    case PB(HostMsg_abort_routine_tag): return h_ok(s, l, id, engine_routine_abort(s->eng));
    case PB(HostMsg_learn_fetch_tag): return h_learn_fetch(s, l, id, m->body.learn_fetch.max);
    case PB(HostMsg_ota_begin_tag): return h_ota_begin(s, l, id, &m->body.ota_begin);
    case PB(HostMsg_ota_chunk_tag): return h_ota_chunk(s, l, id, &m->body.ota_chunk);
    case PB(HostMsg_ota_end_tag): return h_ota_end(s, l, id);
    case PB(HostMsg_ota_pull_tag): {
        PB(OtaPull) *p = &m->body.ota_pull;
        if (s->profile != CA_PROFILE_CONNECTED) return rsp_err(s, l, id, CA_ERR_STATE, "device pull needs the Connected profile");
        if (!s->plat.ota_pull) return h_ok(s, l, id, CA_ERR_UNSUPPORTED);
        if (p->sha256.size != 32) return h_ok(s, l, id, CA_ERR_INVALID);
        return h_ok(s, l, id, s->plat.ota_pull(s->plat.ctx, p->url, p->size, p->sha256.bytes, p->signature.bytes, p->signature.size));
    }
    case PB(HostMsg_sim_control_tag): return h_sim(s, l, id, &m->body.sim_control);
    default: return rsp_err(s, l, id, CA_ERR_UNSUPPORTED, "unknown request");
    }
}

void svc_on_record(svc_t *s, svc_link_t *l, const uint8_t *rec, size_t len) {
    if (!len) return;
    ca_mutex_lock(s->mu);
    if (!l->used) goto out;
    const uint8_t *pb;
    size_t n;
    uint8_t *tmp = NULL;
    if (rec[0] == SEC_REC_PLAIN) {
        pb = rec + 1;
        n = len - 1;
        if (authed(l)) {
            /* A plain record on an authenticated link means the peer started over
             * (e.g. a new host process on the always-open USB serial link): drop the
             * old session so replies are not sealed with keys the peer no longer has. */
            CA_LOGI(TAG, "link %u: new session requested, previous session dropped", (unsigned)l->id);
            memset(&l->sess, 0, sizeof l->sess);
            l->sess.client = -1;
            l->sub_frames = l->sub_stats = l->sub_log = l->sub_learn = false;
        }
    } else if (rec[0] == SEC_REC_SEALED) {
        tmp = malloc(len);
        if (!tmp) goto out;
        memcpy(tmp, rec, len);
        uint8_t *pt;
        int r = sec_open(&l->sess, tmp, len, &pt);
        if (r < 0) {
            CA_LOGW(TAG, "link %u: record rejected (auth)", (unsigned)l->id);
            free(tmp);
            goto out;
        }
        pb = pt;
        n = (size_t)r;
    } else {
        goto out;
    }
    memset(s->req, 0, sizeof *s->req);
    pb_istream_t is = pb_istream_from_buffer(pb, n);
    bool ok = pb_decode(&is, PB(HostMsg_fields), s->req);
    bool plain_ok = s->req->which_body == PB(HostMsg_hello_tag) || s->req->which_body == PB(HostMsg_pair_start_tag) ||
                    s->req->which_body == PB(HostMsg_auth_begin_tag) || s->req->which_body == PB(HostMsg_auth_proof_tag);
    if (!ok) {
        rsp_err(s, l, s->req->id, CA_ERR_INVALID, "malformed request");
    } else if (rec[0] == SEC_REC_PLAIN && !plain_ok) {
        rsp_err(s, l, s->req->id, CA_ERR_AUTH, "authenticate first");
    } else {
        dispatch(s, l, s->req);
    }
    free(tmp);
out:
    ca_mutex_unlock(s->mu);
}

/* ================================================================ streaming */
static bool frame_wanted(const svc_link_t *l, const ca_frame_t *f) {
    if (l->bus_mask && !(l->bus_mask & (1u << f->bus))) return false;
    if (!l->nids) return true;
    for (int i = 0; i < l->nids; i++)
        if (l->ids[i] == f->id) return true;
    return false;
}

static void batch_flush(svc_t *s, svc_link_t *l, batch_t *b, bool learn) {
    if (!b->count) return;
    PB(Event) *e = evt_begin(s);
    e->which_body = PB(Event_frames_tag);
    PB(FrameBatch) *fb = &e->body.frames;
    fb->seq = ++b->seq;
    fb->base_ts_us = b->base;
    fb->count = b->count;
    fb->dropped = b->dropped;
    fb->learn = learn;
    memcpy(fb->records.bytes, b->buf, b->len);
    fb->records.size = (pb_size_t)b->len;
    if (send_out(s, l, false) == CA_OK) b->dropped = 0;
    else b->dropped += b->count;
    b->len = b->count = 0;
}

static void batch_add(svc_t *s, svc_link_t *l, batch_t *b, const ca_frame_t *f, bool learn) {
    uint32_t need = 10u + f->len;
    if (b->count && (b->len + need > BATCH_CAP || f->ts_us < b->base || f->ts_us - b->base > 0xFFFFFF)) batch_flush(s, l, b, learn);
    if (!b->count) {
        b->base = f->ts_us;
        b->started = s->now;
    }
    uint8_t *p = b->buf + b->len;
    uint32_t off = (uint32_t)(f->ts_us - b->base);
    p[0] = f->flags;
    p[1] = f->bus;
    ca_wr_u32le(p + 2, f->id);
    p[6] = f->len;
    p[7] = (uint8_t)off;
    p[8] = (uint8_t)(off >> 8);
    p[9] = (uint8_t)(off >> 16);
    memcpy(p + 10, f->data, f->len);
    b->len += need;
    b->count++;
}

static void stream_frames(svc_t *s) {
    ca_ring_t *ring = engine_frames(s->eng);
    ca_frame_t f;
    int any = 0;
    for (int i = 0; i < SVC_MAX_LINKS; i++) {
        svc_link_t *l = &s->links[i];
        if (!l->used || !authed(l)) continue;
        any |= l->sub_frames || l->sub_learn;
        if (l->max_fps) {
            uint64_t dt = s->now - l->last_refill;
            uint32_t add = (uint32_t)(dt * l->max_fps / 1000000u);
            if (add) {
                l->tokens = CA_MIN(l->max_fps, l->tokens + add);
                l->last_refill = s->now;
            }
        }
    }
    for (int k = 0; k < 4096 && ca_ring_pop(ring, &f); k++) {
        if (!any) continue;
        bool diag = diag_is_diag_id(f.id, f.flags & CA_F_EXT);
        for (int i = 0; i < SVC_MAX_LINKS; i++) {
            svc_link_t *l = &s->links[i];
            if (!l->used || !authed(l)) continue;
            if (l->sub_learn && diag && engine_mode(s->eng) == ENG_MODE_LEARN) batch_add(s, l, &l->learn, &f, true);
            if (!l->sub_frames || !frame_wanted(l, &f)) continue;
            if (l->max_fps) {
                if (!l->tokens) {
                    l->frames.dropped++;
                    continue;
                }
                l->tokens--;
            }
            batch_add(s, l, &l->frames, &f, false);
        }
    }
    uint32_t dropped = ca_ring_take_dropped(ring);
    for (int i = 0; i < SVC_MAX_LINKS; i++) {
        svc_link_t *l = &s->links[i];
        if (!l->used || !authed(l)) continue;
        if (l->sub_frames) l->frames.dropped += dropped;
        if (l->frames.count && s->now - l->frames.started >= BATCH_MAX_AGE_US) batch_flush(s, l, &l->frames, false);
        if (l->learn.count && s->now - l->learn.started >= BATCH_MAX_AGE_US) batch_flush(s, l, &l->learn, true);
    }
}

static void stream_stats(svc_t *s) {
    bool due = false;
    uint32_t period = 1000000;
    for (int i = 0; i < SVC_MAX_LINKS; i++) {
        svc_link_t *l = &s->links[i];
        if (!l->used || !authed(l) || !l->sub_stats) continue;
        period = CA_MIN(period, l->stats_period_us);
        due = true;
    }
    if (!due || s->now < s->next_stats) return;
    s->next_stats = s->now + period;
    static idstat_t st[24];
    uint32_t cursor = 0;
    bool full = s->stats_full;
    s->stats_full = false;
    eng_status_t es;
    engine_status(s->eng, &es);
    for (int round = 0; round < 64; round++) {
        int n = engine_idstats_collect(s->eng, st, 24, full, &cursor);
        if (n == 0) break;
        PB(Event) *e = evt_begin(s);
        e->which_body = PB(Event_id_stats_tag);
        PB(IdStats) *o = &e->body.id_stats;
        o->seq = ++s->stats_seq;
        o->full = full;
        o->total = es.ids_tracked;
        for (int i = 0; i < n; i++) {
            PB(IdStat) *x = &o->stats[o->stats_count++];
            x->bus = (PB(Bus))idstats_key_bus(st[i].key);
            x->id = idstats_key_id(st[i].key);
            x->ext = idstats_key_ext(st[i].key);
            x->fd = st[i].flags & CA_F_FDF;
            x->tx = st[i].flags & CA_F_TX;
            x->blocked = st[i].flags & CA_F_BLOCKED;
            x->count = st[i].count;
            x->rate_x10 = st[i].rate_x10;
            uint64_t age = s->now > st[i].last_ts ? s->now - st[i].last_ts : 0;
            x->age_ms = (uint32_t)CA_MIN(age / 1000u, 0xFFFFFFFFu);
            memcpy(x->data.bytes, st[i].data, st[i].len);
            x->data.size = st[i].len;
            x->change_mask = st[i].change_mask;
        }
        for (int i = 0; i < SVC_MAX_LINKS; i++) {
            svc_link_t *l = &s->links[i];
            if (l->used && authed(l) && l->sub_stats) send_out(s, l, false);
        }
        if (n < 24 || cursor == 0) break;
    }
}

static void stream_logs(svc_t *s) {
    logrec_t lr;
    while (ca_msgq_pop(&s->logq, &lr, sizeof lr) > 0) {
        PB(Event) *e = evt_begin(s);
        e->which_body = PB(Event_log_tag);
        e->body.log.level = lr.level;
        snprintf(e->body.log.tag, sizeof e->body.log.tag, "%s", lr.tag);
        snprintf(e->body.log.msg, sizeof e->body.log.msg, "%s", lr.msg);
        e->body.log.ts_us = lr.ts;
        for (int i = 0; i < SVC_MAX_LINKS; i++) {
            svc_link_t *l = &s->links[i];
            if (l->used && authed(l) && l->sub_log) send_out(s, l, false);
        }
    }
}

static void log_sink(int level, const char *tag, const char *msg, void *ctx) {
    svc_t *s = ctx;
    if (s->in_log) return;
    s->in_log = true;
    logrec_t lr;
    lr.level = (uint8_t)level;
    snprintf(lr.tag, sizeof lr.tag, "%s", tag);
    snprintf(lr.msg, sizeof lr.msg, "%s", msg);
    lr.ts = ca_now_us();
    ca_msgq_push(&s->logq, &lr, sizeof lr);
    s->in_log = false;
}

/* ---- engine events -> responses/events */
static void job_response(svc_t *s, const eng_evt_t *ev, const uint8_t *pl, int n) {
    pending_t *p = take_pending(s, ev->token);
    if (!p) return;
    svc_link_t *l = link_by_id(s, p->link_id);
    if (!l) return;
    if (ev->status && ev->sub != ENG_JOB_SCAN) {
        rsp_err(s, l, p->req_id, ev->status, ev->status == CA_ERR_TIMEOUT ? "no response from vehicle" : NULL);
        return;
    }
    PB(Response) *r = rsp_begin(s, p->req_id);
    switch (p->kind) {
    case K_SCAN: {
        r->which_body = PB(Response_modules_tag);
        int blocked_cnt = 0;
        int accessible_non_obd = 0;
        int obd_cnt = 0;
        for (int o = 0; o + 10 <= n && r->body.modules.modules_count < 48; o += 10) {
            PB(Module) *m = &r->body.modules.modules[r->body.modules.modules_count++];
            m->tx_id = ca_rd_u32le(pl + o);
            m->rx_id = ca_rd_u32le(pl + o + 4);
            m->ext = pl[o + 8];
            m->nrc = pl[o + 9];
            m->blocked = (m->nrc == 0x33);
            bool is_obd = (!m->ext && m->tx_id >= 0x7E0 && m->tx_id <= 0x7E7) ||
                          (m->ext && (m->rx_id & 0x1FFFFF00u) == 0x18DAF100u &&
                           ((m->rx_id & 0xFFu) == 0x10u || (m->rx_id & 0xFFu) == 0x18u));
            if (m->blocked) blocked_cnt++;
            else if (is_obd) obd_cnt++;
            else accessible_non_obd++;
        }
        if (blocked_cnt > 0) {
            r->body.modules.gateway_suspected = true;
            snprintf(r->body.modules.gateway_note, sizeof r->body.modules.gateway_note,
                     "Security gateway (SGW) detected: %d non-OBD module%s returned NRC 0x33 (access denied). "
                     "OBD-II remains available; connect behind the gateway for full UDS access.",
                     blocked_cnt, blocked_cnt == 1 ? "" : "s");
        } else if (obd_cnt > 0 && accessible_non_obd == 0) {
            r->body.modules.gateway_suspected = true;
            snprintf(r->body.modules.gateway_note, sizeof r->body.modules.gateway_note,
                     "Only OBD-II powertrain module%s responded (0x7E8+). A security gateway (SGW) may be "
                     "blocking non-OBD module access from the OBD port.",
                     obd_cnt == 1 ? "" : "s");
        }
        break;
    }
    case K_VIN: {
        r->which_body = PB(Response_vin_tag);
        bool got = false;
        for (int o = 0; o + 6 <= n && !got;) {
            uint16_t len = ca_rd_u16le(pl + o + 4);
            if (!diag_parse_vin(pl + o + 6, len, r->body.vin.vin)) got = true;
            o += 6 + len;
        }
        if (!got) return rsp_err(s, l, p->req_id, CA_ERR_NOT_FOUND, "vehicle did not report a VIN");
        snprintf(s->vin, sizeof s->vin, "%s", r->body.vin.vin);
        break;
    }
    case K_DTC_OBD:
    case K_DTC_UDS: {
        r->which_body = PB(Response_dtcs_tag);
        for (int o = 0; o + 6 <= n;) {
            uint32_t rx = ca_rd_u32le(pl + o);
            uint16_t len = ca_rd_u16le(pl + o + 4);
            diag_dtc_t d[64];
            int k = p->kind == K_DTC_OBD ? diag_parse_obd_dtcs(pl + o + 6, len, rx, d, 64) : diag_parse_uds_dtcs(pl + o + 6, len, rx, d, 64);
            for (int i = 0; i < k && r->body.dtcs.dtcs_count < 64; i++) {
                PB(Dtc) *x = &r->body.dtcs.dtcs[r->body.dtcs.dtcs_count++];
                x->code = d[i].code;
                x->status = d[i].status;
                x->ecu = d[i].ecu;
                x->uds = p->kind == K_DTC_UDS;
                diag_dtc_format(d[i].code, x->uds, x->text);
            }
            o += 6 + len;
        }
        break;
    }
    case K_RAW:
    case K_READINESS:
    case K_CLEAR:
    default: {
        PB(RawResult) *rr;
        if (p->kind == K_READINESS) {
            r->which_body = PB(Response_readiness_tag);
            rr = &r->body.readiness;
        } else {
            r->which_body = PB(Response_raw_tag);
            rr = &r->body.raw;
        }
        rr->status = (PB(Status))status_of(ev->status);
        for (int o = 0; o + 6 <= n && rr->responses_count < 8;) {
            uint16_t len = ca_rd_u16le(pl + o + 4);
            PB(DiagResponse) *d = &rr->responses[rr->responses_count++];
            d->rx_id = ca_rd_u32le(pl + o);
            memcpy(d->data.bytes, pl + o + 6, CA_MIN(len, sizeof d->data.bytes));
            d->data.size = (pb_size_t)CA_MIN(len, sizeof d->data.bytes);
            o += 6 + len;
        }
        if (p->kind == K_CLEAR) {
            bool neg = false;
            for (pb_size_t i = 0; i < rr->responses_count; i++) neg |= rr->responses[i].data.size && rr->responses[i].data.bytes[0] == 0x7F;
            if (neg) r->status = PB(ERR_NRC);
        }
        break;
    }
    }
    send_out(s, l, false);
}

static const char *bus_kind(uint8_t sub) {
    switch (sub) {
    case ENG_BUS_TOOL_DETECTED: return "tool_detected";
    case ENG_BUS_TOOL_GONE: return "tool_gone";
    case ENG_BUS_OFF: return "bus_off";
    case ENG_BUS_RECOVERED: return "recovered";
    case ENG_BUS_ERRORS: return "errors";
    case ENG_BUS_RATE_MISMATCH: return "rate_mismatch";
    default: return "?";
    }
}

static void engine_events(svc_t *s) {
    eng_evt_t ev;
    int n;
    for (int k = 0; k < 32 && (n = engine_next_event(s->eng, &ev, s->payload, DIAG_RESP_BUF + 512)) >= 0; k++) {
        switch (ev.type) {
        case ENG_EV_MODE: {
            PB(Event) *e = evt_begin(s);
            e->which_body = PB(Event_mode_tag);
            e->body.mode.mode = (PB(Mode))ev.mode;
            broadcast(s);
            break;
        }
        case ENG_EV_BUS: {
            PB(Event) *e = evt_begin(s);
            e->which_body = PB(Event_bus_tag);
            e->body.bus.bus = (PB(Bus))ev.bus;
            snprintf(e->body.bus.kind, sizeof e->body.bus.kind, "%s", bus_kind(ev.sub));
            broadcast(s);
            break;
        }
        case ENG_EV_JOB: job_response(s, &ev, s->payload, n); break;
        case ENG_EV_SIGNAL: {
            PB(Event) *e = evt_begin(s);
            e->which_body = PB(Event_signals_tag);
            e->body.signals.ts_us = ev.ts_us;
            for (int o = 0; o + 6 <= n && e->body.signals.responses_count < 8;) {
                uint16_t len = ca_rd_u16le(s->payload + o + 4);
                PB(DiagResponse) *d = &e->body.signals.responses[e->body.signals.responses_count++];
                d->rx_id = ca_rd_u32le(s->payload + o);
                d->data.size = (pb_size_t)CA_MIN(len, sizeof d->data.bytes);
                memcpy(d->data.bytes, s->payload + o + 6, d->data.size);
                o += 6 + len;
            }
            broadcast(s);
            break;
        }
        case ENG_EV_ROUTINE: {
            if (ev.rtn.state == RTN_ST_DONE || ev.rtn.state == RTN_ST_FAILED || ev.rtn.state == RTN_ST_ABORTED)
                s->rtn_link_id = 0;
            PB(Event) *e = evt_begin(s);
            e->which_body = PB(Event_routine_tag);
            PB(RoutineEvent) *r = &e->body.routine;
            r->state = ev.rtn.state;
            r->step = ev.rtn.step;
            r->progress = ev.rtn.progress;
            snprintf(r->text, sizeof r->text, "%s", ev.rtn.text);
            for (int i = 0; i < ev.rtn.n_choices && i < 4; i++) snprintf(r->choices[r->choices_count++], 24, "%s", ev.rtn.choices[i]);
            r->result = ev.rtn.result;
            r->nrc = ev.rtn.nrc;
            broadcast(s);
            break;
        }
        case ENG_EV_AUTOBAUD: {
            pending_t *p = ev.token ? take_pending(s, ev.token) : NULL;
            svc_link_t *l = p ? link_by_id(s, p->link_id) : NULL;
            PB(AutoBaudResult) ab = {(PB(Bus))ev.bus, ev.status == CA_OK, ev.nominal_bps, ev.data_bps, ev.fd};
            if (l) {
                PB(Response) *r = rsp_begin(s, p->req_id);
                r->which_body = PB(Response_auto_baud_tag);
                r->body.auto_baud = ab;
                send_out(s, l, false);
            }
            PB(Event) *e = evt_begin(s);
            e->which_body = PB(Event_auto_baud_tag);
            e->body.auto_baud = ab;
            broadcast(s);
            if (ev.status == CA_OK) {
                bool ap = true;
                saved_bus_t sb;
                size_t sz = sizeof sb;
                if (s->plat.kv_get && !s->plat.kv_get(s->plat.ctx, "buscfg", &sb, &sz) && sb.magic == 0xCA0B0001u) ap = sb.auto_pass;
                save_bus(s, ap);
            }
            break;
        }
        default: break;
        }
    }
}

void svc_poll(svc_t *s, uint64_t now) {
    ca_mutex_lock(s->mu);
    s->now = now;
    engine_events(s);
    stream_frames(s);
    stream_stats(s);
    stream_logs(s);
    if (now >= s->next_status) {
        s->next_status = now + STATUS_PERIOD_US;
        for (int i = 0; i < SVC_MAX_LINKS; i++) {
            svc_link_t *l = &s->links[i];
            if (!l->used || !authed(l) || !(l->sub_frames || l->sub_stats)) continue;
            PB(Event) *e = evt_begin(s);
            e->which_body = PB(Event_status_tag);
            fill_status(s, l, &e->body.status);
            send_out(s, l, false);
        }
    }
    if (s->pairing_until && s->pairing_until != UINT64_MAX && now > s->pairing_until) {
        s->pairing_until = 0;
        CA_LOGI(TAG, "pairing window closed");
    }
    ca_mutex_unlock(s->mu);
}

/* ================================================================ lifecycle */
svc_t *svc_create(engine_t *eng, const ca_platform_t *plat, sim_world_t *sim) {
    svc_t *s = ca_big_alloc(sizeof *s);
    if (!s) return NULL;
    s->eng = eng;
    s->plat = *plat;
    s->sim = sim;
    s->mu = ca_mutex_create();
    s->req = ca_big_alloc(sizeof *s->req);
    s->out = ca_big_alloc(sizeof *s->out);
    s->enc_cap = PB(DeviceMsg_size) + 16;
    s->enc = ca_big_alloc(s->enc_cap);
    s->seal = ca_big_alloc(s->enc_cap + SEC_OVERHEAD);
    s->payload = ca_big_alloc(DIAG_RESP_BUF + 512);
    s->filebuf = ca_big_alloc(RTN_MAX_IMAGE);
    s->ota_pem = ca_ota_pubkey_pem;
    if (!s->mu || !s->req || !s->out || !s->enc || !s->seal || !s->payload || !s->filebuf || ca_msgq_init(&s->logq, LOGQ_BYTES)) {
        svc_destroy(s);
        return NULL;
    }
    s->boot_us = s->now = ca_now_us();
    s->profile = CA_PROFILE_UNSET;
    load_persisted(s);
    if (nclients(s) == 0) {
        s->pairing_until = UINT64_MAX; /* unpaired device: pairing open until the first client pairs */
        CA_LOGI(TAG, "no paired clients: pairing open");
    }
    ca_log_add_sink(log_sink, s);
    return s;
}

void svc_destroy(svc_t *s) {
    if (!s) return;
    ca_log_remove_sink(log_sink, s);
    if (s->put_f) fclose(s->put_f);
    ca_msgq_deinit(&s->logq);
    ca_big_free(s->req);
    ca_big_free(s->out);
    ca_big_free(s->enc);
    ca_big_free(s->seal);
    ca_big_free(s->payload);
    ca_big_free(s->filebuf);
    if (s->mu) ca_mutex_destroy(s->mu);
    ca_big_free(s);
}

svc_link_t *svc_link_open(svc_t *s, ca_transport_t t, svc_send_fn send, void *tctx, uint32_t max_record) {
    ca_mutex_lock(s->mu);
    svc_link_t *l = NULL;
    for (int i = 0; i < SVC_MAX_LINKS; i++) {
        if (s->links[i].used) continue;
        l = &s->links[i];
        memset(l, 0, sizeof *l);
        l->used = true;
        l->id = ++s->next_link_id;
        l->t = t;
        l->send = send;
        l->tctx = tctx;
        l->max_record = max_record ? max_record : 65535;
        l->sess.client = -1;
        break;
    }
    ca_mutex_unlock(s->mu);
    if (l) CA_LOGI(TAG, "link %u open (%s)", (unsigned)l->id, t == CA_T_BLE ? "BLE" : t == CA_T_WS ? "Wi-Fi" : "serial");
    else CA_LOGW(TAG, "link table full");
    return l;
}

void svc_link_close(svc_t *s, svc_link_t *l) {
    if (!l) return;
    bool abort_rtn = false;
    ca_mutex_lock(s->mu);
    CA_LOGI(TAG, "link %u closed", (unsigned)l->id);
    if (s->rtn_link_id && s->rtn_link_id == l->id) {
        s->rtn_link_id = 0;
        abort_rtn = true;
    }
    memset(&l->sess, 0, sizeof l->sess);
    l->used = false;
    ca_mutex_unlock(s->mu);
    if (abort_rtn) {
        CA_LOGW(TAG, "client disconnected mid-routine; aborting and running cleanup");
        engine_routine_abort_reason(s->eng, "client disconnected mid-routine");
    }
}

void svc_open_pairing(svc_t *s, uint32_t seconds) {
    ca_mutex_lock(s->mu);
    if (s->pairing_until != UINT64_MAX) s->pairing_until = ca_now_us() + (uint64_t)seconds * 1000000u;
    CA_LOGI(TAG, "pairing window open for %u s", (unsigned)seconds);
    ca_mutex_unlock(s->mu);
}

bool svc_pairing_open(svc_t *s) { return s->pairing_until == UINT64_MAX || ca_now_us() < s->pairing_until; }
int svc_clients_count(svc_t *s) { return nclients(s); }
ca_profile_t svc_profile(svc_t *s) { return s->profile; }
void svc_set_ota_pubkey(svc_t *s, const char *pem) { s->ota_pem = pem; }
