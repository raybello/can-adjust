#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>

#include "ca/diag.h"
#include "ca/engine.h"

#define TAG "engine"

#define SWQ 64
#define MAX_JOBS 8
#define EVQ_BYTES (96 * 1024)
#define EV_SCRATCH (sizeof(eng_evt_t) + DIAG_RESP_BUF + 512)
#define RESP_TMP (DIAG_RESP_BUF + 6 * DIAG_MAX_RESP)
#define LAT_BUCKET_US 25
#define LAT_BUCKETS 400
#define TOOL_ACTIVE_US 2000000u
#define AB_WINDOW_US 300000u

static const uint32_t k_ab_nominal[] = {500000, 250000, 1000000, 125000};
static const uint32_t k_ab_data[] = {2000000, 4000000, 5000000, 1000000, 8000000};

typedef struct {
    mcp_t mcp;
    eng_bus_cfg_t cfg;
    mcp_op_t op;
    bool up;
    atomic_int irq;
    ca_frame_t txq[SWQ];
    int txh, txn;
    uint32_t rx_total, tx_total, blocked, errors;
    uint32_t win_rx, win_tx;
    uint64_t win_bus_us;
    uint32_t rx_fps, tx_fps, load_x10;
    uint64_t last_rx, last_sync, last_status, last_rx_check;
    uint8_t last_state;
    uint32_t last_can_errors;
    uint64_t err_only_since, last_autobaud;
    /* auto-baud */
    bool ab_running;
    int ab_n, ab_d;
    uint64_t ab_deadline, ab_token;
    uint32_t ab_frames, ab_err_base;
    bool ab_seen_fd;
    eng_bus_cfg_t ab_saved;
} port_t;

typedef struct {
    bool used;
    uint8_t dir;
    bool ext;
    uint32_t id, fc_id;
    uint64_t until;
} bstream_t;

enum { OWNER_NONE = 0, OWNER_JOB, OWNER_PID, OWNER_ROUTINE };

struct engine {
    engine_cfg_t cfg;
    ca_mutex_t *mu;
    port_t port[CA_BUS_COUNT];
    eng_mode_t mode;
    uint8_t def_action;
    eng_rule_t rules[ENG_MAX_RULES];
    int nrules;
    bstream_t bs[8];
    idstats_t ids;
    ca_ring_t frames, learn;
    ca_msgq_t evq;
    uint8_t *ev_scratch;
    uint8_t *ev_build;
    uint8_t *resp_tmp;

    diag_client_t dc;
    int dc_owner;
    eng_job_t *jobs[MAX_JOBS];
    int job_head, job_count;
    eng_job_t *cur_job;

    /* module scan */
    bool scanning;
    bool scan_ext_phase, scan_include_29;
    uint32_t scan_next;
    uint32_t scan_batch[16];
    int scan_batch_n;
    uint64_t scan_deadline;
    struct {
        uint32_t tx, rx;
        bool ext;
        uint8_t nrc;
    } found[48];
    int nfound;

    /* PID polling */
    uint32_t pid_tx;
    bool pid_ext;
    uint8_t pids[16];
    int npids, pid_idx;
    uint32_t pid_interval_ms;
    uint64_t pid_next;

    /* routine */
    rtn_vm_t vm;
    uint64_t rtn_token;
    bool rtn_running;

    uint32_t lat_hist[LAT_BUCKETS];
    uint32_t lat_count, lat_max;
    uint64_t now, last_tick;
    bool tool_active;
    bool auto_pass;
};

const char *engine_mode_str(eng_mode_t m) {
    switch (m) {
    case ENG_MODE_IDLE: return "idle";
    case ENG_MODE_PASS_THROUGH: return "pass-through";
    case ENG_MODE_LEARN: return "learn";
    case ENG_MODE_SCANNER: return "scanner";
    case ENG_MODE_ROUTINE: return "routine";
    default: return "?";
    }
}

/* ---------------------------------------------------------------- events */
static void ev_push(engine_t *e, eng_evt_t *ev, const void *payload, uint32_t len) {
    ev->ts_us = e->now;
    ev->payload_len = len;
    memcpy(e->ev_build, ev, sizeof *ev);
    if (len) memcpy(e->ev_build + sizeof *ev, payload, len);
    if (!ca_msgq_push(&e->evq, e->ev_build, (uint32_t)sizeof *ev + len)) CA_LOGW(TAG, "event queue full");
}

static void ev_simple(engine_t *e, uint8_t type, uint8_t bus, uint8_t sub) {
    eng_evt_t ev = {0};
    ev.type = type;
    ev.bus = bus;
    ev.sub = sub;
    ev.mode = (uint8_t)e->mode;
    ev.nominal_bps = e->port[bus].cfg.nominal_bps;
    ev.data_bps = e->port[bus].cfg.data_bps;
    ev.fd = e->port[bus].cfg.fd;
    ev_push(e, &ev, NULL, 0);
}

int engine_next_event(engine_t *e, eng_evt_t *ev, uint8_t *payload, uint32_t cap) {
    int n = ca_msgq_pop(&e->evq, e->ev_scratch, (uint32_t)EV_SCRATCH);
    if (n <= 0) return CA_ERR_NOT_FOUND;
    memcpy(ev, e->ev_scratch, sizeof *ev);
    uint32_t len = CA_MIN(ev->payload_len, cap);
    if (len && payload) memcpy(payload, e->ev_scratch + sizeof *ev, len);
    return (int)len;
}

/* ---------------------------------------------------------------- ports */
static mcp_op_t desired_op(const engine_t *e, int b) {
    switch (e->mode) {
    case ENG_MODE_PASS_THROUGH:
    case ENG_MODE_LEARN: return MCP_OP_NORMAL;
    case ENG_MODE_SCANNER:
    case ENG_MODE_ROUTINE: return b == CA_BUS_VEHICLE ? MCP_OP_NORMAL : MCP_OP_LISTEN_ONLY;
    default: return MCP_OP_LISTEN_ONLY;
    }
}

static int port_configure(engine_t *e, int b, const eng_bus_cfg_t *cfg, mcp_op_t op) {
    port_t *p = &e->port[b];
    mcp_cfg_t c = {.sysclk_hz = e->cfg.sysclk_hz,
                   .nominal_bps = cfg->nominal_bps,
                   .data_bps = cfg->data_bps,
                   .fd = cfg->fd,
                   .op = op};
    int r = mcp_configure(&p->mcp, &c);
    p->op = op;
    p->up = r == CA_OK;
    p->txn = 0;
    if (r) CA_LOGE(TAG, "bus%d: configure %u/%u fd=%d failed: %s", b, (unsigned)cfg->nominal_bps, (unsigned)cfg->data_bps,
                   cfg->fd, ca_err_str(r));
    return r;
}

static void apply_mode(engine_t *e) {
    for (int b = 0; b < CA_BUS_COUNT; b++) {
        port_t *p = &e->port[b];
        if (p->ab_running || !p->up) continue;
        mcp_op_t op = desired_op(e, b);
        if (op != p->op) {
            if (mcp_set_op(&p->mcp, op) == CA_OK) p->op = op;
            else port_configure(e, b, &p->cfg, op);
        }
    }
}

static void set_mode_locked(engine_t *e, eng_mode_t m) {
    if (m == e->mode) return;
    CA_LOGI(TAG, "mode %s -> %s", engine_mode_str(e->mode), engine_mode_str(m));
    if (e->mode == ENG_MODE_LEARN || m == ENG_MODE_LEARN) ca_ring_clear(&e->learn);
    e->mode = m;
    memset(e->bs, 0, sizeof e->bs);
    apply_mode(e);
    ev_simple(e, ENG_EV_MODE, 0, 0);
}

static int port_tx(engine_t *e, int b, const ca_frame_t *f) {
    port_t *p = &e->port[b];
    if (!p->up || p->op == MCP_OP_LISTEN_ONLY || p->op == MCP_OP_CONFIG) return CA_ERR_STATE;
    if (p->txn == 0) {
        int r = mcp_tx(&p->mcp, f);
        if (r != CA_ERR_AGAIN) return r;
    }
    if (p->txn >= SWQ) return CA_ERR_AGAIN;
    p->txq[(p->txh + p->txn) % SWQ] = *f;
    p->txn++;
    return CA_OK;
}

static void port_flush(engine_t *e, int b) {
    port_t *p = &e->port[b];
    while (p->txn) {
        int r = mcp_tx(&p->mcp, &p->txq[p->txh]);
        if (r == CA_ERR_AGAIN) break;
        p->txh = (p->txh + 1) % SWQ;
        p->txn--;
    }
}

/* ---------------------------------------------------------------- rules */
static int isotp_payload_base(const ca_frame_t *f) {
    if (f->len < 1) return -1;
    uint8_t pci = f->data[0] >> 4;
    if (pci == 0) return (f->data[0] & 0x0F) ? 1 : 2;
    if (pci == 1) return (f->len >= 2 && (((f->data[0] & 0x0F) << 8) | f->data[1])) ? 2 : 6;
    return -1;
}

static bool rule_match(const eng_rule_t *r, uint8_t dir, const ca_frame_t *f) {
    if (!r->enabled) return false;
    if (r->dir != RULE_DIR_BOTH && r->dir != dir) return false;
    if (r->ext != ((f->flags & CA_F_EXT) != 0)) return false;
    if ((f->id & r->mask) != (r->can_id & r->mask)) return false;
    if (r->match_payload) {
        int base = r->isotp_offset ? isotp_payload_base(f) : 0;
        if (base < 0) return false;
        int idx = base + r->payload_offset;
        if (idx >= f->len) return false;
        if ((f->data[idx] & r->payload_mask) != (r->payload_value & r->payload_mask)) return false;
    }
    return true;
}

static uint8_t rules_eval(engine_t *e, int b, const ca_frame_t *f) {
    uint8_t dir = b == CA_BUS_VEHICLE ? RULE_DIR_V2T : RULE_DIR_T2V;
    bool ext = f->flags & CA_F_EXT;
    uint8_t pci = f->len ? f->data[0] >> 4 : 0xF;
    for (int i = 0; i < 8; i++) {
        bstream_t *s = &e->bs[i];
        if (!s->used) continue;
        if (e->now > s->until) {
            s->used = false;
            continue;
        }
        if (s->dir == dir && s->id == f->id && s->ext == ext) {
            if (pci == 2) return RULE_BLOCK;
            s->used = false; /* new message on this id: stream over */
        } else if (s->dir != dir && s->fc_id == f->id && s->ext == ext && pci == 3) {
            return RULE_BLOCK; /* flow control for a blocked transfer */
        }
    }
    for (int i = 0; i < e->nrules; i++) {
        eng_rule_t *r = &e->rules[i];
        if (!rule_match(r, dir, f)) continue;
        r->hits++;
        if (r->action == RULE_BLOCK && pci == 1) {
            for (int k = 0; k < 8; k++) {
                if (e->bs[k].used) continue;
                e->bs[k] = (bstream_t){true, dir, ext, f->id, diag_req_for_resp(f->id, ext), e->now + 5000000u};
                if (!ext && f->id < 0x7E8) e->bs[k].fc_id = f->id + 8u; /* request -> response id */
                break;
            }
        }
        return r->action;
    }
    return e->def_action;
}

/* ---------------------------------------------------------------- frames */
static void lat_record(engine_t *e, uint64_t rx_ts) {
    uint64_t d = e->now > rx_ts ? e->now - rx_ts : 0;
    uint32_t us = d > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)d;
    uint32_t k = us / LAT_BUCKET_US;
    if (k >= LAT_BUCKETS) k = LAT_BUCKETS - 1;
    e->lat_hist[k]++;
    e->lat_count++;
    if (us > e->lat_max) e->lat_max = us;
}

static void scan_check(engine_t *e, const ca_frame_t *f);

static void on_frame(engine_t *e, int b, ca_frame_t *f) {
    port_t *p = &e->port[b];
    p->rx_total++;
    p->win_rx++;
    p->win_bus_us += ca_frame_duration_us(f, p->cfg.nominal_bps, p->cfg.data_bps);
    p->last_rx = e->now;
    if (p->ab_running) {
        p->ab_frames++;
        if (f->flags & CA_F_FDF) p->ab_seen_fd = true;
    }
    int other = b ^ 1;
    bool bridging = (e->mode == ENG_MODE_PASS_THROUGH || e->mode == ENG_MODE_LEARN) && !p->ab_running &&
                    e->port[other].up && !e->port[other].ab_running;
    bool forward = false;
    if (bridging) {
        forward = rules_eval(e, b, f) == RULE_PASS;
        if (!forward) {
            f->flags |= CA_F_BLOCKED;
            p->blocked++;
        }
    }
    idstats_update(&e->ids, f);
    ca_ring_push(&e->frames, f);
    if (e->mode == ENG_MODE_LEARN && diag_is_diag_id(f->id, f->flags & CA_F_EXT)) ca_ring_push(&e->learn, f);
    if (b == CA_BUS_VEHICLE) {
        diag_on_frame(&e->dc, f);
        if (e->scanning) scan_check(e, f);
    }
    if (forward) {
        ca_frame_t o = *f;
        o.bus = (uint8_t)other;
        o.flags &= (uint8_t)~(CA_F_TX | CA_F_BLOCKED | CA_F_ESI);
        if ((o.flags & CA_F_FDF) && !e->port[other].cfg.fd) {
            e->port[other].errors++; /* cannot carry FD on a classic-only side */
        } else if (port_tx(e, other, &o) == CA_OK) {
            lat_record(e, f->ts_us);
        }
    }
    if (b == CA_BUS_TOOL) {
        if (!e->tool_active) {
            e->tool_active = true;
            ev_simple(e, ENG_EV_BUS, CA_BUS_TOOL, ENG_BUS_TOOL_DETECTED);
            if (e->auto_pass && e->mode == ENG_MODE_IDLE) set_mode_locked(e, ENG_MODE_PASS_THROUGH);
        }
    }
}

static void port_service(engine_t *e, int b, bool force) {
    port_t *p = &e->port[b];
    if (!p->up) return;
    bool irq = atomic_exchange(&p->irq, 0) != 0;
    if (irq || force || e->now - p->last_rx_check >= 2000) {
        p->last_rx_check = e->now;
        ca_frame_t f;
        for (int i = 0; i < 128; i++) {
            int r = mcp_rx(&p->mcp, &f);
            if (r != 1) break;
            on_frame(e, b, &f);
        }
        for (int i = 0; i < 32; i++) {
            int r = mcp_tef(&p->mcp, &f);
            if (r != 1) break;
            p->tx_total++;
            p->win_tx++;
            p->win_bus_us += ca_frame_duration_us(&f, p->cfg.nominal_bps, p->cfg.data_bps);
            idstats_update(&e->ids, &f);
            ca_ring_push(&e->frames, &f);
        }
    }
    if (p->txn) port_flush(e, b);
    if (e->now - p->last_sync >= 200000) {
        mcp_time_sync(&p->mcp, e->now);
        p->last_sync = e->now;
    }
    if (e->now - p->last_status >= 20000) {
        p->last_status = e->now;
        mcp_poll_status(&p->mcp);
        uint8_t st = p->mcp.stats.state;
        if (st != p->last_state) {
            if (st == 3) ev_simple(e, ENG_EV_BUS, (uint8_t)b, ENG_BUS_OFF);
            else if (p->last_state == 3) ev_simple(e, ENG_EV_BUS, (uint8_t)b, ENG_BUS_RECOVERED);
            p->last_state = st;
        }
        if (p->mcp.stats.can_errors != p->last_can_errors) {
            p->errors += p->mcp.stats.can_errors - p->last_can_errors;
            p->last_can_errors = p->mcp.stats.can_errors;
            if (!p->ab_running && e->now - p->last_rx > 1000000u) {
                if (!p->err_only_since) p->err_only_since = e->now;
            }
        } else if (e->now - p->last_rx < 1000000u) {
            p->err_only_since = 0;
        }
    }
}

/* ---------------------------------------------------------------- autobaud */
static void ab_try(engine_t *e, int b) {
    port_t *p = &e->port[b];
    eng_bus_cfg_t c = p->cfg;
    c.nominal_bps = k_ab_nominal[p->ab_n];
    c.data_bps = k_ab_data[p->ab_d];
    c.fd = true;
    port_configure(e, b, &c, MCP_OP_LISTEN_ONLY);
    p->cfg = c;
    p->ab_frames = 0;
    p->ab_seen_fd = false;
    mcp_poll_status(&p->mcp);
    p->ab_err_base = p->mcp.stats.can_errors;
    p->ab_deadline = e->now + AB_WINDOW_US;
}

static void ab_finish(engine_t *e, int b, bool found) {
    port_t *p = &e->port[b];
    p->ab_running = false;
    p->last_autobaud = e->now;
    p->err_only_since = 0;
    if (found) {
        p->cfg.fd = p->ab_seen_fd;
        if (!p->cfg.fd) p->cfg.data_bps = p->cfg.nominal_bps;
        p->cfg.auto_baud = p->ab_saved.auto_baud;
        p->cfg.termination = p->ab_saved.termination;
        CA_LOGI(TAG, "bus%d: auto-baud found %u/%u fd=%d", b, (unsigned)p->cfg.nominal_bps, (unsigned)p->cfg.data_bps,
                p->cfg.fd);
    } else {
        p->cfg = p->ab_saved;
        CA_LOGW(TAG, "bus%d: auto-baud found no traffic", b);
    }
    port_configure(e, b, &p->cfg, desired_op(e, b));
    eng_evt_t ev = {0};
    ev.type = ENG_EV_AUTOBAUD;
    ev.bus = (uint8_t)b;
    ev.status = found ? CA_OK : CA_ERR_NOT_FOUND;
    ev.token = p->ab_token;
    ev.nominal_bps = p->cfg.nominal_bps;
    ev.data_bps = p->cfg.data_bps;
    ev.fd = p->cfg.fd;
    ev.mode = (uint8_t)e->mode;
    ev_push(e, &ev, NULL, 0);
}

static void ab_start(engine_t *e, int b, uint64_t token) {
    port_t *p = &e->port[b];
    if (!p->ab_running) p->ab_saved = p->cfg;
    p->ab_running = true;
    p->ab_token = token;
    p->ab_n = 0;
    p->ab_d = 0;
    CA_LOGI(TAG, "bus%d: auto-baud started", b);
    ab_try(e, b);
}

static void ab_poll(engine_t *e, int b) {
    port_t *p = &e->port[b];
    if (!p->ab_running) return;
    uint32_t errs = p->mcp.stats.can_errors - p->ab_err_base;
    /* need a long enough look to catch FD frames that only appear every ~100 ms */
    bool early = p->ab_frames >= 200 && errs == 0;
    if (!early && e->now < p->ab_deadline) return;
    if (p->ab_frames >= 2 && errs == 0) {
        ab_finish(e, b, true);
    } else if (p->ab_frames >= 1 && errs > 0) {
        /* nominal phase right, data phase wrong */
        if (++p->ab_d >= (int)CA_ARRAY_SIZE(k_ab_data)) {
            p->ab_seen_fd = false;
            ab_finish(e, b, true);
        } else {
            ab_try(e, b);
        }
    } else {
        p->ab_d = 0;
        if (++p->ab_n >= (int)CA_ARRAY_SIZE(k_ab_nominal)) ab_finish(e, b, false);
        else ab_try(e, b);
    }
}

/* ---------------------------------------------------------------- diag */
static int dc_send(void *ctx, const ca_frame_t *f) {
    engine_t *e = ctx;
    return port_tx(e, CA_BUS_VEHICLE, f);
}

static uint32_t pack_responses(engine_t *e, uint8_t *out, uint32_t cap) {
    uint32_t o = 0;
    for (int i = 0; i < e->dc.nresp; i++) {
        uint32_t len, rx;
        const uint8_t *d = diag_resp_data(&e->dc, i, &len, &rx);
        if (o + 6 + len > cap) break;
        ca_wr_u32le(out + o, rx);
        ca_wr_u16le(out + o + 4, (uint16_t)len);
        memcpy(out + o + 6, d, len);
        o += 6 + len;
    }
    return o;
}

static void dc_done(void *ctx, diag_client_t *c, int status) {
    engine_t *e = ctx;
    (void)c;
    int owner = e->dc_owner;
    e->dc_owner = OWNER_NONE;
    if (owner == OWNER_ROUTINE) {
        rtn_vm_on_diag_done(&e->vm, status);
        e->dc_owner = OWNER_ROUTINE;
        return;
    }
    uint8_t *tmp = e->resp_tmp;
    uint32_t len = pack_responses(e, tmp, RESP_TMP);
    eng_evt_t ev = {0};
    ev.status = status;
    ev.mode = (uint8_t)e->mode;
    if (owner == OWNER_JOB && e->cur_job) {
        ev.type = ENG_EV_JOB;
        ev.sub = e->cur_job->type;
        ev.token = e->cur_job->token;
        ev_push(e, &ev, tmp, len);
        free(e->cur_job);
        e->cur_job = NULL;
    } else if (owner == OWNER_PID) {
        ev.type = ENG_EV_SIGNAL;
        if (status == CA_OK) ev_push(e, &ev, tmp, len);
    }
}

static void scan_send_batch(engine_t *e) {
    e->scan_batch_n = 0;
    int max = e->scan_ext_phase ? 16 : 8;
    while (e->scan_batch_n < max) {
        uint32_t tx;
        if (!e->scan_ext_phase) {
            if (e->scan_next > 0xF7) break;
            tx = 0x700u + e->scan_next++;
            if (tx == 0x7DF) continue;
        } else {
            if (e->scan_next > 0xFF) break;
            tx = 0x18DA00F1u | (e->scan_next++ << 8);
        }
        ca_frame_t f = {0};
        f.id = tx;
        if (e->scan_ext_phase) f.flags |= CA_F_EXT;
        f.len = 8;
        memset(f.data, 0xCC, 8);
        f.data[0] = 0x02;
        f.data[1] = 0x3E;
        f.data[2] = 0x00;
        port_tx(e, CA_BUS_VEHICLE, &f);
        e->scan_batch[e->scan_batch_n++] = tx;
    }
    e->scan_deadline = e->now + 60000u;
}

static void scan_check(engine_t *e, const ca_frame_t *f) {
    if (f->flags & CA_F_TX) return;
    bool ext = f->flags & CA_F_EXT;
    if (ext != e->scan_ext_phase || f->len < 3 || (f->data[0] >> 4) != 0) return;
    bool pos = (f->data[1] == 0x7E);
    bool neg = (f->data[1] == 0x7F && f->data[2] == 0x3E);
    if (!pos && !neg) return;
    uint8_t nrc = (neg && f->len >= 4) ? f->data[3] : 0;
    for (int i = 0; i < e->scan_batch_n; i++) {
        uint32_t tx = e->scan_batch[i];
        if (diag_resp_for_req(tx, ext) != f->id) continue;
        for (int k = 0; k < e->nfound; k++)
            if (e->found[k].tx == tx) return;
        if (e->nfound < (int)CA_ARRAY_SIZE(e->found)) {
            e->found[e->nfound].tx = tx;
            e->found[e->nfound].rx = f->id;
            e->found[e->nfound].ext = ext;
            e->found[e->nfound].nrc = nrc;
            e->nfound++;
        }
        return;
    }
}

static void scan_poll(engine_t *e) {
    if (!e->scanning || e->now < e->scan_deadline) return;
    if (e->port[CA_BUS_VEHICLE].txn && e->now < e->scan_deadline + 200000u) return;
    bool exhausted = e->scan_ext_phase ? e->scan_next > 0xFF : e->scan_next > 0xF7;
    if (exhausted && !e->scan_ext_phase && e->scan_include_29) {
        e->scan_ext_phase = true;
        e->scan_next = 0;
        exhausted = false;
    }
    if (!exhausted) {
        scan_send_batch(e);
        return;
    }
    e->scanning = false;
    uint8_t out[48 * 10];
    uint32_t o = 0;
    for (int i = 0; i < e->nfound; i++) {
        ca_wr_u32le(out + o, e->found[i].tx);
        ca_wr_u32le(out + o + 4, e->found[i].rx);
        out[o + 8] = e->found[i].ext;
        out[o + 9] = e->found[i].nrc;
        o += 10;
    }
    eng_evt_t ev = {0};
    ev.type = ENG_EV_JOB;
    ev.sub = ENG_JOB_SCAN;
    ev.status = CA_OK;
    ev.token = e->cur_job ? e->cur_job->token : 0;
    ev_push(e, &ev, out, o);
    CA_LOGI(TAG, "module scan: %d modules", e->nfound);
    free(e->cur_job);
    e->cur_job = NULL;
}

static void jobs_poll(engine_t *e) {
    if (e->cur_job || diag_busy(&e->dc) || e->rtn_running || e->scanning) return;
    if (e->port[CA_BUS_VEHICLE].op != MCP_OP_NORMAL) return;
    if (e->job_count) {
        eng_job_t *j = e->jobs[e->job_head];
        e->job_head = (e->job_head + 1) % MAX_JOBS;
        e->job_count--;
        e->cur_job = j;
        int r = CA_OK;
        if (j->type == ENG_JOB_SCAN) {
            e->scanning = true;
            e->scan_ext_phase = false;
            e->scan_include_29 = j->include_29bit;
            e->scan_next = 0;
            e->nfound = 0;
            scan_send_batch(e);
            return;
        }
        e->dc_owner = OWNER_JOB;
        e->dc.p2_ms = j->timeout_ms ? j->timeout_ms : 150;
        if (j->type == ENG_JOB_FUNC) r = diag_request_func(&e->dc, j->ext, j->data, j->len);
        else r = diag_request_phys(&e->dc, j->tx_id, j->rx_id, j->ext, j->data, j->len);
        if (r) {
            e->dc_owner = OWNER_NONE;
            eng_evt_t ev = {0};
            ev.type = ENG_EV_JOB;
            ev.sub = j->type;
            ev.status = r;
            ev.token = j->token;
            ev_push(e, &ev, NULL, 0);
            free(j);
            e->cur_job = NULL;
        }
        return;
    }
    if (e->npids && e->now >= e->pid_next) {
        uint8_t q[7];
        int n = 0;
        q[n++] = 0x01;
        while (n < 7 && e->pid_idx < e->npids) q[n++] = e->pids[e->pid_idx++];
        if (e->pid_idx >= e->npids) {
            e->pid_idx = 0;
            e->pid_next = e->now + (uint64_t)e->pid_interval_ms * 1000u;
        }
        e->dc_owner = OWNER_PID;
        e->dc.p2_ms = 100;
        int r = e->pid_tx ? diag_request_phys(&e->dc, e->pid_tx, diag_resp_for_req(e->pid_tx, e->pid_ext), e->pid_ext, q,
                                              (uint32_t)n)
                          : diag_request_func(&e->dc, e->pid_ext, q, (uint32_t)n);
        if (r) e->dc_owner = OWNER_NONE;
    }
}

/* ---------------------------------------------------------------- routine */
static int vm_send_raw(void *ctx, const ca_frame_t *f) {
    engine_t *e = ctx;
    return port_tx(e, CA_BUS_VEHICLE, f);
}

static void vm_event(void *ctx, const rtn_event_t *rev) {
    engine_t *e = ctx;
    eng_evt_t ev = {0};
    ev.type = ENG_EV_ROUTINE;
    ev.token = e->rtn_token;
    ev.rtn = *rev;
    ev.status = (int32_t)rev->result;
    ev.mode = (uint8_t)e->mode;
    ev_push(e, &ev, NULL, 0);
}

static void routine_poll(engine_t *e) {
    if (!e->rtn_running) return;
    rtn_vm_poll(&e->vm, e->now);
    if (!rtn_vm_active(&e->vm)) {
        e->rtn_running = false;
        e->dc_owner = OWNER_NONE;
        rtn_vm_free(&e->vm);
        if (e->mode == ENG_MODE_ROUTINE) set_mode_locked(e, ENG_MODE_SCANNER);
    }
}

/* ---------------------------------------------------------------- tick */
static void tick(engine_t *e) {
    uint64_t dt = e->now - e->last_tick;
    if (dt < 1000000u) return;
    e->last_tick = e->now;
    idstats_tick(&e->ids, e->now);
    for (int b = 0; b < CA_BUS_COUNT; b++) {
        port_t *p = &e->port[b];
        p->rx_fps = (uint32_t)((uint64_t)p->win_rx * 1000000u / dt);
        p->tx_fps = (uint32_t)((uint64_t)p->win_tx * 1000000u / dt);
        p->load_x10 = (uint32_t)(p->win_bus_us * 1000u / dt);
        if (p->load_x10 > 1000) p->load_x10 = 1000;
        p->win_rx = p->win_tx = 0;
        p->win_bus_us = 0;
        /* a bus that only shows errors for > 1 s is likely at another bit rate */
        if (p->cfg.auto_baud && !p->ab_running && p->err_only_since && e->now - p->err_only_since > 1000000u &&
            e->now - p->last_autobaud > 10000000u) {
            ev_simple(e, ENG_EV_BUS, (uint8_t)b, ENG_BUS_RATE_MISMATCH);
            ab_start(e, b, 0);
        }
    }
    if (e->tool_active && e->now - e->port[CA_BUS_TOOL].last_rx > TOOL_ACTIVE_US) {
        e->tool_active = false;
        ev_simple(e, ENG_EV_BUS, CA_BUS_TOOL, ENG_BUS_TOOL_GONE);
    }
}

/* ---------------------------------------------------------------- public */
int engine_create(engine_t **out, const engine_cfg_t *cfg) {
    engine_t *e = ca_big_alloc(sizeof *e);
    if (!e) return CA_ERR_NO_SPACE;
    e->cfg = *cfg;
    if (!e->cfg.sysclk_hz) e->cfg.sysclk_hz = 40000000;
    if (!e->cfg.frame_ring_pow2) e->cfg.frame_ring_pow2 = 4096;
    if (!e->cfg.learn_ring_pow2) e->cfg.learn_ring_pow2 = 8192;
    e->mu = ca_mutex_create();
    e->ev_scratch = ca_big_alloc(EV_SCRATCH);
    e->ev_build = ca_big_alloc(EV_SCRATCH);
    e->resp_tmp = ca_big_alloc(RESP_TMP);
    e->auto_pass = cfg->auto_pass;
    e->def_action = RULE_PASS;
    int r = CA_OK;
    if (!e->mu || !e->ev_scratch || !e->ev_build || !e->resp_tmp) r = CA_ERR_NO_SPACE;
    if (!r) r = ca_ring_init(&e->frames, sizeof(ca_frame_t), e->cfg.frame_ring_pow2);
    if (!r) r = ca_ring_init(&e->learn, sizeof(ca_frame_t), e->cfg.learn_ring_pow2);
    if (!r) r = ca_msgq_init(&e->evq, EVQ_BYTES);
    if (!r) r = idstats_init(&e->ids);
    if (!r) r = diag_client_init(&e->dc, dc_send, e);
    if (r) {
        engine_destroy(e);
        return r;
    }
    e->dc.done = dc_done;
    e->dc.done_ctx = e;
    rtn_vm_init(&e->vm, &e->dc);
    e->vm.send_raw = vm_send_raw;
    e->vm.on_event = vm_event;
    e->vm.ctx = e;
    e->now = e->last_tick = ca_now_us();
    e->mode = ENG_MODE_IDLE;
    for (int b = 0; b < CA_BUS_COUNT; b++) {
        port_t *p = &e->port[b];
        p->cfg = cfg->bus[b];
        if (b == CA_BUS_VEHICLE) p->cfg.termination = false; /* CAN1 is never terminated */
        if (!p->cfg.nominal_bps) p->cfg.nominal_bps = 500000;
        if (!p->cfg.data_bps) p->cfg.data_bps = p->cfg.fd ? 2000000 : p->cfg.nominal_bps;
        int ir = mcp_init(&p->mcp, &cfg->spi[b], (uint8_t)b);
        if (ir) {
            CA_LOGE(TAG, "bus%d: MCP2518FD not responding (%s)", b, ca_err_str(ir));
            continue;
        }
        port_configure(e, b, &p->cfg, desired_op(e, b));
        p->last_rx = 0;
        if (p->up && p->cfg.auto_baud) ab_start(e, b, 0);
    }
    *out = e;
    return CA_OK;
}

void engine_destroy(engine_t *e) {
    if (!e) return;
    rtn_vm_free(&e->vm);
    diag_client_deinit(&e->dc);
    idstats_deinit(&e->ids);
    ca_msgq_deinit(&e->evq);
    ca_ring_deinit(&e->learn);
    ca_ring_deinit(&e->frames);
    for (int i = 0; i < e->job_count; i++) free(e->jobs[(e->job_head + i) % MAX_JOBS]);
    free(e->cur_job);
    ca_big_free(e->ev_scratch);
    ca_big_free(e->ev_build);
    ca_big_free(e->resp_tmp);
    if (e->mu) ca_mutex_destroy(e->mu);
    ca_big_free(e);
}

void engine_notify_irq(engine_t *e, int bus) { atomic_store(&e->port[bus & 1].irq, 1); }

uint64_t engine_poll(engine_t *e, uint64_t now) {
    ca_mutex_lock(e->mu);
    e->now = now;
    for (int b = 0; b < CA_BUS_COUNT; b++) {
        port_service(e, b, false);
        ab_poll(e, b);
    }
    diag_poll(&e->dc, now);
    routine_poll(e);
    scan_poll(e);
    jobs_poll(e);
    for (int b = 0; b < CA_BUS_COUNT; b++)
        if (e->port[b].txn) port_flush(e, b);
    tick(e);
    ca_mutex_unlock(e->mu);
    return now + 1000;
}

int engine_set_mode(engine_t *e, eng_mode_t m) {
    if (m > ENG_MODE_ROUTINE) return CA_ERR_INVALID;
    ca_mutex_lock(e->mu);
    int r = CA_OK;
    if (e->rtn_running && m != ENG_MODE_ROUTINE) r = CA_ERR_BUSY;
    else if (m == ENG_MODE_ROUTINE && !e->rtn_running) r = CA_ERR_STATE;
    else set_mode_locked(e, m);
    ca_mutex_unlock(e->mu);
    return r;
}

eng_mode_t engine_mode(engine_t *e) {
    ca_mutex_lock(e->mu);
    eng_mode_t m = e->mode;
    ca_mutex_unlock(e->mu);
    return m;
}

void engine_set_auto_pass(engine_t *e, bool on) {
    ca_mutex_lock(e->mu);
    e->auto_pass = on;
    ca_mutex_unlock(e->mu);
}

int engine_set_bus_cfg(engine_t *e, int b, const eng_bus_cfg_t *cfg) {
    if (b < 0 || b >= CA_BUS_COUNT) return CA_ERR_INVALID;
    mcp_bt_t bt;
    if (mcp_bittiming_calc(e->cfg.sysclk_hz, cfg->nominal_bps, 800, false, &bt)) return CA_ERR_INVALID;
    if (cfg->fd && mcp_bittiming_calc(e->cfg.sysclk_hz, cfg->data_bps, 750, true, &bt)) return CA_ERR_INVALID;
    ca_mutex_lock(e->mu);
    port_t *p = &e->port[b];
    p->ab_running = false;
    p->cfg = *cfg;
    if (b == CA_BUS_VEHICLE) p->cfg.termination = false; /* CAN1 is never terminated */
    if (!p->cfg.fd) p->cfg.data_bps = p->cfg.nominal_bps;
    int r = port_configure(e, b, &p->cfg, desired_op(e, b));
    if (r == CA_OK && b == CA_BUS_TOOL) ca_hal_set_can2_term(p->cfg.termination);
    ca_mutex_unlock(e->mu);
    return r;
}

int engine_get_bus_cfg(engine_t *e, int b, eng_bus_cfg_t *cfg) {
    if (b < 0 || b >= CA_BUS_COUNT) return CA_ERR_INVALID;
    ca_mutex_lock(e->mu);
    *cfg = e->port[b].ab_running ? e->port[b].ab_saved : e->port[b].cfg;
    ca_mutex_unlock(e->mu);
    return CA_OK;
}

int engine_autobaud(engine_t *e, int b, uint64_t token) {
    if (b < 0 || b >= CA_BUS_COUNT) return CA_ERR_INVALID;
    ca_mutex_lock(e->mu);
    int r = CA_OK;
    if (!e->port[b].up && !e->port[b].mcp.ready) r = CA_ERR_IO;
    else if (e->rtn_running && b == CA_BUS_VEHICLE) r = CA_ERR_BUSY;
    else ab_start(e, b, token);
    ca_mutex_unlock(e->mu);
    return r;
}

int engine_set_rules(engine_t *e, uint8_t def, const eng_rule_t *rules, int n) {
    if (n < 0 || n > ENG_MAX_RULES || def > RULE_BLOCK) return CA_ERR_INVALID;
    for (int i = 0; i < n; i++)
        if (rules[i].action > RULE_BLOCK || rules[i].dir > RULE_DIR_T2V) return CA_ERR_INVALID;
    ca_mutex_lock(e->mu);
    e->def_action = def;
    if (n) memcpy(e->rules, rules, sizeof(eng_rule_t) * (size_t)n);
    for (int i = 0; i < n; i++) e->rules[i].hits = 0;
    e->nrules = n;
    memset(e->bs, 0, sizeof e->bs);
    ca_mutex_unlock(e->mu);
    return CA_OK;
}

int engine_get_rules(engine_t *e, uint8_t *def, eng_rule_t *rules, int max) {
    ca_mutex_lock(e->mu);
    if (def) *def = e->def_action;
    int n = CA_MIN(max, e->nrules);
    if (n > 0) memcpy(rules, e->rules, sizeof(eng_rule_t) * (size_t)n);
    ca_mutex_unlock(e->mu);
    return n;
}

/* Diagnostics need the vehicle side active: switch to SCANNER when safe. */
static int ensure_scanner(engine_t *e) {
    if (e->rtn_running) return CA_ERR_BUSY;
    if (e->mode == ENG_MODE_SCANNER) return CA_OK;
    if ((e->mode == ENG_MODE_PASS_THROUGH || e->mode == ENG_MODE_LEARN) && e->tool_active) return CA_ERR_BUSY;
    set_mode_locked(e, ENG_MODE_SCANNER);
    return CA_OK;
}

int engine_submit_job(engine_t *e, const eng_job_t *job) {
    if (job->type < ENG_JOB_FUNC || job->type > ENG_JOB_SCAN) return CA_ERR_INVALID;
    if (job->type != ENG_JOB_SCAN && (job->len == 0 || job->len > DIAG_MSG_MAX)) return CA_ERR_INVALID;
    if (job->type == ENG_JOB_FUNC && job->len > 7) return CA_ERR_INVALID;
    ca_mutex_lock(e->mu);
    int r = ensure_scanner(e);
    if (!r && e->job_count >= MAX_JOBS) r = CA_ERR_BUSY;
    if (!r) {
        eng_job_t *j = malloc(sizeof *j);
        if (!j) {
            r = CA_ERR_NO_SPACE;
        } else {
            *j = *job;
            e->jobs[(e->job_head + e->job_count) % MAX_JOBS] = j;
            e->job_count++;
        }
    }
    ca_mutex_unlock(e->mu);
    return r;
}

int engine_pid_poll(engine_t *e, uint32_t tx, bool ext, const uint8_t *pids, int n, uint32_t interval_ms) {
    if (n < 0 || n > 16) return CA_ERR_INVALID;
    ca_mutex_lock(e->mu);
    int r = n ? ensure_scanner(e) : CA_OK;
    if (!r) {
        e->pid_tx = tx;
        e->pid_ext = ext;
        memcpy(e->pids, pids, (size_t)n);
        e->npids = n;
        e->pid_idx = 0;
        e->pid_interval_ms = interval_ms < 50 ? 50 : interval_ms;
        e->pid_next = e->now;
    }
    ca_mutex_unlock(e->mu);
    return r;
}

int engine_routine_start(engine_t *e, const uint8_t *img, uint32_t len, const char *vin, uint64_t token) {
    ca_mutex_lock(e->mu);
    int r = ensure_scanner(e);
    if (!r && (e->cur_job || e->scanning)) r = CA_ERR_BUSY;
    if (!r) {
        if (diag_busy(&e->dc)) diag_abort(&e->dc);
        e->dc_owner = OWNER_ROUTINE;
        e->vm.vin_check = vin && vin[0];
        snprintf(e->vm.vin, sizeof e->vm.vin, "%s", vin ? vin : "");
        e->rtn_token = token;
        e->npids = 0;
        r = rtn_vm_start(&e->vm, img, len, e->now);
        if (r) {
            e->dc_owner = OWNER_NONE;
        } else {
            e->rtn_running = true;
            set_mode_locked(e, ENG_MODE_ROUTINE);
        }
    }
    ca_mutex_unlock(e->mu);
    return r;
}

int engine_routine_input(engine_t *e, uint32_t choice) {
    ca_mutex_lock(e->mu);
    int r = rtn_vm_input(&e->vm, choice);
    ca_mutex_unlock(e->mu);
    return r;
}

int engine_routine_abort_reason(engine_t *e, const char *reason) {
    ca_mutex_lock(e->mu);
    int r = rtn_vm_active(&e->vm) ? CA_OK : CA_ERR_STATE;
    rtn_vm_abort_reason(&e->vm, reason);
    ca_mutex_unlock(e->mu);
    return r;
}

int engine_routine_abort(engine_t *e) {
    return engine_routine_abort_reason(e, NULL);
}

int engine_send(engine_t *e, int b, const ca_frame_t *f) {
    if (b < 0 || b >= CA_BUS_COUNT) return CA_ERR_INVALID;
    ca_mutex_lock(e->mu);
    int r = port_tx(e, b, f);
    ca_mutex_unlock(e->mu);
    return r;
}

static uint32_t lat_pct(const engine_t *e, uint32_t permille) {
    if (!e->lat_count) return 0;
    uint64_t target = ((uint64_t)e->lat_count * permille + 999) / 1000, acc = 0;
    for (int i = 0; i < LAT_BUCKETS; i++) {
        acc += e->lat_hist[i];
        if (acc >= target) return (uint32_t)(i + 1) * LAT_BUCKET_US;
    }
    return LAT_BUCKETS * LAT_BUCKET_US;
}

void engine_status(engine_t *e, eng_status_t *st) {
    memset(st, 0, sizeof *st);
    ca_mutex_lock(e->mu);
    st->mode = (uint8_t)e->mode;
    for (int b = 0; b < CA_BUS_COUNT; b++) {
        port_t *p = &e->port[b];
        st->bus[b].cfg = p->ab_running ? p->ab_saved : p->cfg;
        st->bus[b].up = p->up;
        st->bus[b].active = p->last_rx && e->now - p->last_rx < 2000000u;
        st->bus[b].autobaud_running = p->ab_running;
        st->bus[b].state = p->mcp.stats.state;
        st->bus[b].tec = p->mcp.stats.tec;
        st->bus[b].rec = p->mcp.stats.rec;
        st->bus[b].rx_total = p->rx_total;
        st->bus[b].tx_total = p->tx_total;
        st->bus[b].errors = p->errors;
        st->bus[b].overflows = p->mcp.stats.rx_overflows;
        st->bus[b].rx_fps = p->rx_fps;
        st->bus[b].tx_fps = p->tx_fps;
        st->bus[b].load_x10 = p->load_x10;
        st->bus[b].blocked_total = p->blocked;
    }
    st->lat_p99_us = lat_pct(e, 990);
    st->lat_max_us = e->lat_max;
    st->lat_count = e->lat_count;
    st->tool_active = e->tool_active;
    st->routine_active = e->rtn_running;
    st->ids_tracked = e->ids.used;
    st->frame_ring_dropped = atomic_load(&e->frames.dropped);
    st->learn_ring_dropped = atomic_load(&e->learn.dropped);
    ca_mutex_unlock(e->mu);
}

int engine_idstats_collect(engine_t *e, idstat_t *out, int max, bool full, uint32_t *cursor) {
    ca_mutex_lock(e->mu);
    int n = idstats_collect(&e->ids, out, max, full, cursor);
    ca_mutex_unlock(e->mu);
    return n;
}

void engine_idstats_clear(engine_t *e) {
    ca_mutex_lock(e->mu);
    idstats_clear(&e->ids);
    ca_mutex_unlock(e->mu);
}

ca_ring_t *engine_frames(engine_t *e) { return &e->frames; }
ca_ring_t *engine_learn(engine_t *e) { return &e->learn; }
