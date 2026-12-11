/*
 * Simulated vehicle: a set of diagnostic ECUs (OBD-II J1979 + UDS ISO 14229)
 * plus background broadcast traffic driven by a simple drive-cycle model.
 *
 * ECUs (11-bit / 29-bit physical request -> response):
 *   ENGINE 7E0->7E8 / 18DA10F1->18DAF110   OBD + UDS, VIN, DTCs, freeze frame
 *   TRANS  7E1->7E9 / 18DA18F1->18DAF118   OBD + UDS
 *   ABS    760->768 / 18DA28F1->18DAF128   UDS, brake-bleed routine 0x0200
 *   EPB    752->75A / 18DA53F1->18DAF153   UDS, SecurityAccess 0x27, service mode 0x0301/0x0302
 *   BCM    726->72E / 18DA40F1->18DAF140   UDS, oil-life DID 0x0101 (write), IO control
 *   SRS    737->73F / 18DA58F1->18DAF158   UDS, read-only
 * Functional: 7DF / 18DB33F1 (OBD ECUs only).
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#include "ca/sim.h"
#include "sim_internal.h"

#define TAG "simveh"

/* ------------------------------------------------------------ software node */
static bool sw_peek(vbus_node_t *nd, ca_frame_t *out) {
    swnode_t *n = nd->ctx;
    if (!n->count) return false;
    *out = n->q[n->head];
    return true;
}

static void sw_pop(swnode_t *n) {
    n->head = (n->head + 1) % SWNODE_QUEUE;
    n->count--;
    n->attempts = 0;
}

static void sw_tx_done(vbus_node_t *nd, const ca_frame_t *f, uint64_t t, int result) {
    swnode_t *n = nd->ctx;
    if (!n->count) return;
    bool ok = result == VBUS_TX_OK;
    if (ok) {
        n->tx_ok++;
        sw_pop(n);
        if (n->on_tx) n->on_tx(n, f, t, true);
        return;
    }
    n->tx_fail++;
    if (n->max_attempts && ++n->attempts >= n->max_attempts) {
        sw_pop(n);
        if (n->on_tx) n->on_tx(n, f, t, false);
    }
}

static void sw_rx(vbus_node_t *nd, const ca_frame_t *f, uint64_t t) {
    swnode_t *n = nd->ctx;
    n->rx_count++;
    if (n->on_rx) n->on_rx(n, f, t);
}

static const vbus_node_ops_t k_sw_ops = {sw_peek, sw_tx_done, sw_rx, NULL};

void swnode_init(swnode_t *n, vbus_t *bus, const char *name, void *owner) {
    memset(n, 0, sizeof *n);
    n->node.name = name;
    n->node.ops = &k_sw_ops;
    n->node.ctx = n;
    n->node.online = true;
    n->node.fd_capable = true;
    n->node.nominal_bps = 500000;
    n->node.data_bps = 2000000;
    n->owner = owner;
    if (bus) vbus_attach(bus, &n->node);
}

int swnode_send(swnode_t *n, const ca_frame_t *f) {
    if (n->count >= SWNODE_QUEUE) return CA_ERR_AGAIN;
    ca_frame_t *q = &n->q[(n->head + n->count) % SWNODE_QUEUE];
    *q = *f;
    q->ts_us = n->now;
    n->count++;
    return CA_OK;
}

/* ------------------------------------------------------------ addressing */
static const struct {
    const char *name;
    uint16_t req11, resp11;
    uint8_t addr29;
    bool obd;
} k_ecus[SIM_ECU_COUNT] = {
    [SIM_ECU_ENGINE] = {"ENGINE", 0x7E0, 0x7E8, 0x10, true},
    [SIM_ECU_TRANS] = {"TRANS", 0x7E1, 0x7E9, 0x18, true},
    [SIM_ECU_ABS] = {"ABS", 0x760, 0x768, 0x28, false},
    [SIM_ECU_EPB] = {"EPB", 0x752, 0x75A, 0x53, false},
    [SIM_ECU_BCM] = {"BCM", 0x726, 0x72E, 0x40, false},
    [SIM_ECU_SRS] = {"SRS", 0x737, 0x73F, 0x58, false},
};

void sim_ecu_addr(int kind, bool ext29, uint32_t *req, uint32_t *resp) {
    if (ext29) {
        *req = 0x18DA00F1u | ((uint32_t)k_ecus[kind].addr29 << 8);
        *resp = 0x18DAF100u | k_ecus[kind].addr29;
    } else {
        *req = k_ecus[kind].req11;
        *resp = k_ecus[kind].resp11;
    }
}

uint32_t sim_func_addr(bool ext29) { return ext29 ? 0x18DB33F1u : 0x7DFu; }

const char *sim_ecu_name(int kind) { return kind >= 0 && kind < SIM_ECU_COUNT ? k_ecus[kind].name : "?"; }

uint32_t sim_epb_key(uint32_t seed) {
    uint32_t k = seed ^ 0x5A5A5A5Au;
    k = (k << 7) | (k >> 25);
    return k + 0x13572468u;
}

/* ------------------------------------------------------------ vehicle */
typedef struct ecu {
    int kind;
    struct sim_vehicle *veh;
    uint32_t req, resp;
    bool obd;
    isotp_link_t link;
    uint8_t txb[4096], rxb[4096];
    uint8_t session;
    bool unlocked;
    uint32_t seed;
    bool seed_issued;
    uint64_t s3_deadline;
    uint32_t dtc[8];
    uint8_t dtc_status[8];
    int ndtc;
    uint32_t pending[4];
    int npending;
    uint32_t permanent[4];
    int nperm;
    bool def_pending;
    uint64_t def_at;
    uint8_t def_buf[16];
    uint32_t def_len;
    uint32_t requests;
} ecu_t;

typedef struct {
    uint32_t id;
    uint16_t period_ms;
    uint8_t len;
    bool fd;
    uint8_t ctr;
    uint64_t next;
} bcast_t;

struct sim_vehicle {
    sim_vehicle_cfg_t cfg;
    swnode_t node;
    vbus_t *bus;
    ecu_t ecu[SIM_ECU_COUNT];
    uint32_t func_id;
    char vin[18];
    uint64_t t0, now;
    double speed, rpm, coolant, fuel;
    bcast_t bc[64];
    int nbc;
    /* state machines */
    uint8_t bleed_mask;
    int bleed_wheel;
    bool bleed_active;
    uint64_t bleed_until;
    bool epb_service;
    int epb_op;
    uint64_t epb_until;
    int oil_life;
    bool oil_reset;
    bool mil;
    uint32_t clears, resets;
    uint32_t rng;
};

static uint32_t vrnd(sim_vehicle_t *v) {
    v->rng = v->rng * 1664525u + 1013904223u;
    return v->rng;
}

static int ecu_send_frame(void *ctx, const ca_frame_t *f) {
    ecu_t *e = ctx;
    return swnode_send(&e->veh->node, f);
}

static void reply(ecu_t *e, const uint8_t *d, uint32_t n) {
    if (isotp_busy(&e->link)) {
        CA_LOGD(TAG, "%s: reply dropped (busy)", sim_ecu_name(e->kind));
        return;
    }
    isotp_send(&e->link, d, n, e->veh->now);
}

static void nrc(ecu_t *e, uint8_t sid, uint8_t code) {
    uint8_t r[3] = {0x7F, sid, code};
    reply(e, r, 3);
}

/* ---- OBD helpers */
static void put_bitmap(uint8_t *out, const uint8_t *pids, int n, uint8_t base) {
    memset(out, 0, 4);
    for (int i = 0; i < n; i++) {
        if (pids[i] <= base || pids[i] > base + 32) continue;
        int b = pids[i] - base - 1;
        out[b / 8] |= (uint8_t)(0x80 >> (b % 8));
    }
}

static const uint8_t k_engine_pids[] = {0x01, 0x04, 0x05, 0x0C, 0x0D, 0x0F, 0x10, 0x11, 0x1C, 0x1F,
                                        0x20, 0x21, 0x2F, 0x33, 0x40, 0x42, 0x46, 0x5C};
static const uint8_t k_trans_pids[] = {0x01, 0x0D, 0x1C};

/* Returns bytes written for a PID (after the PID byte), or -1 when unsupported. */
static int pid_value(ecu_t *e, uint8_t pid, uint8_t *o) {
    sim_vehicle_t *v = e->veh;
    const uint8_t *list = e->kind == SIM_ECU_ENGINE ? k_engine_pids : k_trans_pids;
    int n = e->kind == SIM_ECU_ENGINE ? (int)sizeof k_engine_pids : (int)sizeof k_trans_pids;
    if (pid % 0x20 == 0) {
        if (pid > 0x40) return -1;
        put_bitmap(o, list, n, pid);
        return 4;
    }
    bool ok = false;
    for (int i = 0; i < n; i++) ok |= list[i] == pid;
    if (!ok) return -1;
    uint32_t r = (uint32_t)(v->rpm * 4.0);
    switch (pid) {
    case 0x01: {
        int cnt = e->ndtc;
        o[0] = (uint8_t)((v->mil && e->kind == SIM_ECU_ENGINE ? 0x80 : 0) | (cnt & 0x7F));
        o[1] = 0x07;                            /* spark ignition, misfire/fuel/comp supported, complete */
        o[2] = 0xE5;                            /* cat, evap, O2, O2 heater, EGR supported */
        o[3] = v->clears ? 0xE5 : 0x00;         /* after a clear, monitors are incomplete */
        return 4;
    }
    case 0x04: o[0] = (uint8_t)(20 + v->speed / 3); return 1;
    case 0x05: o[0] = (uint8_t)(v->coolant + 40); return 1;
    case 0x0C: o[0] = (uint8_t)(r >> 8); o[1] = (uint8_t)r; return 2;
    case 0x0D: o[0] = (uint8_t)v->speed; return 1;
    case 0x0F: o[0] = (uint8_t)(25 + 40); return 1;
    case 0x10: { uint32_t maf = (uint32_t)((2.0 + v->rpm / 400.0) * 100); o[0] = (uint8_t)(maf >> 8); o[1] = (uint8_t)maf; return 2; }
    case 0x11: o[0] = (uint8_t)(30 + v->speed); return 1;
    case 0x1C: o[0] = 0x01; return 1; /* OBD-II (CARB) */
    case 0x1F: { uint32_t s = (uint32_t)((v->now - v->t0) / 1000000u); o[0] = (uint8_t)(s >> 8); o[1] = (uint8_t)s; return 2; }
    case 0x21: o[0] = 0; o[1] = v->mil ? 42 : 0; return 2;
    case 0x2F: o[0] = (uint8_t)(v->fuel * 255 / 100); return 1;
    case 0x33: o[0] = 101; return 1;
    case 0x42: o[0] = 0x36; o[1] = 0xB0; return 2; /* 14.0 V */
    case 0x46: o[0] = 22 + 40; return 1;
    case 0x5C: o[0] = (uint8_t)(v->coolant + 5 + 40); return 1;
    default: return -1;
    }
}

static void obd_request(ecu_t *e, const uint8_t *q, uint32_t n, bool functional) {
    sim_vehicle_t *v = e->veh;
    uint8_t r[128];
    uint32_t o = 0;
    uint8_t sid = q[0];
    r[o++] = (uint8_t)(sid + 0x40);
    switch (sid) {
    case 0x01:
        for (uint32_t i = 1; i < n && i <= 6; i++) {
            uint8_t tmp[8];
            int k = pid_value(e, q[i], tmp);
            if (k < 0) continue;
            r[o++] = q[i];
            memcpy(r + o, tmp, (size_t)k);
            o += (uint32_t)k;
        }
        if (o == 1) {
            if (!functional) nrc(e, sid, 0x12);
            return;
        }
        break;
    case 0x02: {
        if (n < 3 || e->kind != SIM_ECU_ENGINE || !e->ndtc) {
            if (!functional) nrc(e, sid, 0x12);
            return;
        }
        r[o++] = q[1];
        r[o++] = q[2];
        if (q[1] == 0x02) {
            r[o++] = (uint8_t)(e->dtc[0] >> 16);
            r[o++] = (uint8_t)(e->dtc[0] >> 8);
        } else if (q[1] == 0x0C) {
            r[o++] = 0x0C;
            r[o++] = 0x80;
        } else if (q[1] == 0x0D) {
            r[o++] = 0;
        } else if (q[1] == 0x05) {
            r[o++] = 90 + 40;
        } else {
            if (!functional) nrc(e, sid, 0x12);
            return;
        }
        break;
    }
    case 0x03:
    case 0x07:
    case 0x0A: {
        uint32_t *list = sid == 0x03 ? e->dtc : sid == 0x07 ? e->pending : e->permanent;
        int cnt = sid == 0x03 ? e->ndtc : sid == 0x07 ? e->npending : e->nperm;
        r[o++] = (uint8_t)cnt;
        for (int i = 0; i < cnt; i++) {
            r[o++] = (uint8_t)(list[i] >> 16);
            r[o++] = (uint8_t)(list[i] >> 8);
        }
        break;
    }
    case 0x04:
        e->ndtc = 0;
        e->npending = 0;
        if (e->kind == SIM_ECU_ENGINE) {
            v->mil = false;
            v->clears++;
        }
        break;
    case 0x09: {
        if (n < 2) return;
        uint8_t pid = q[1];
        r[o++] = pid;
        if (pid == 0x00) {
            static const uint8_t p9[] = {0x02, 0x04, 0x0A};
            put_bitmap(r + o, p9, 3, 0);
            o += 4;
        } else if (pid == 0x02 && e->kind == SIM_ECU_ENGINE) {
            r[o++] = 1;
            memcpy(r + o, v->vin, 17);
            o += 17;
        } else if (pid == 0x04) {
            r[o++] = 1;
            char cal[17];
            snprintf(cal, sizeof cal, "CAL-%s-0001", sim_ecu_name(e->kind));
            memset(r + o, 0, 16);
            memcpy(r + o, cal, strlen(cal) > 16 ? 16 : strlen(cal));
            o += 16;
        } else if (pid == 0x0A) {
            r[o++] = 1;
            char nm[21];
            snprintf(nm, sizeof nm, "ECM-%s", sim_ecu_name(e->kind));
            memset(r + o, 0, 20);
            memcpy(r + o, nm, strlen(nm));
            o += 20;
        } else {
            if (!functional) nrc(e, sid, 0x12);
            return;
        }
        break;
    }
    default:
        if (!functional) nrc(e, sid, 0x11);
        return;
    }
    reply(e, r, o);
}

static bool session_ok(ecu_t *e, uint8_t sid) {
    if (e->session == 0x03 || e->session == 0x02) return true;
    nrc(e, sid, 0x7F); /* service not supported in active session */
    return false;
}

static void put_str_did(uint8_t *r, uint32_t *o, const char *s, size_t len) {
    size_t n = strlen(s);
    memset(r + *o, ' ', len);
    memcpy(r + *o, s, n > len ? len : n);
    *o += (uint32_t)len;
}

static void uds_request(ecu_t *e, const uint8_t *q, uint32_t n, bool functional) {
    sim_vehicle_t *v = e->veh;
    uint8_t r[256];
    uint32_t o = 0;
    uint8_t sid = q[0];
    e->s3_deadline = v->now + 5000000u;
    r[o++] = (uint8_t)(sid + 0x40);
    switch (sid) {
    case 0x10:
        if (n < 2) return nrc(e, sid, 0x13);
        if (q[1] < 1 || q[1] > 3) return nrc(e, sid, 0x12);
        e->session = q[1];
        if (q[1] == 1) e->unlocked = false;
        r[o++] = q[1];
        r[o++] = 0x00; r[o++] = 0x32; r[o++] = 0x01; r[o++] = 0xF4; /* P2 50 ms, P2* 5000 ms */
        break;
    case 0x3E:
        if (n >= 2 && (q[1] & 0x80)) return; /* suppress positive response */
        r[o++] = 0x00;
        break;
    case 0x11:
        if (n < 2) return nrc(e, sid, 0x13);
        e->session = 1;
        e->unlocked = false;
        v->resets++;
        r[o++] = q[1];
        break;
    case 0x22: {
        if (n < 3) return nrc(e, sid, 0x13);
        for (uint32_t i = 1; i + 1 < n; i += 2) {
            uint16_t did = (uint16_t)((q[i] << 8) | q[i + 1]);
            r[o++] = q[i];
            r[o++] = q[i + 1];
            char tmp[32];
            if (did == 0xF190) {
                memcpy(r + o, v->vin, 17);
                o += 17;
            } else if (did == 0xF187) {
                snprintf(tmp, sizeof tmp, "SIM-%s-123", sim_ecu_name(e->kind));
                put_str_did(r, &o, tmp, 16);
            } else if (did == 0xF18C) {
                snprintf(tmp, sizeof tmp, "SN00%04d", 1000 + e->kind);
                put_str_did(r, &o, tmp, 10);
            } else if (did == 0x0101 && e->kind == SIM_ECU_BCM) {
                r[o++] = (uint8_t)v->oil_life;
            } else {
                return nrc(e, sid, 0x31);
            }
        }
        break;
    }
    case 0x2E: {
        if (n < 4) return nrc(e, sid, 0x13);
        uint16_t did = (uint16_t)((q[1] << 8) | q[2]);
        if (e->kind != SIM_ECU_BCM || did != 0x0101) return nrc(e, sid, 0x31);
        if (!session_ok(e, sid)) return;
        v->oil_life = q[3];
        if (q[3] == 100) v->oil_reset = true;
        r[o++] = q[1];
        r[o++] = q[2];
        break;
    }
    case 0x2F:
        if (n < 4) return nrc(e, sid, 0x13);
        if (e->kind != SIM_ECU_BCM) return nrc(e, sid, 0x11);
        memcpy(r + o, q + 1, 3);
        o += 3;
        r[o++] = 0x01;
        break;
    case 0x19:
        if (n < 3) return nrc(e, sid, 0x13);
        if (q[1] == 0x01) {
            r[o++] = 0x01; r[o++] = 0xFF; r[o++] = 0x01;
            r[o++] = 0; r[o++] = (uint8_t)e->ndtc;
        } else if (q[1] == 0x02) {
            r[o++] = 0x02;
            r[o++] = 0xFF;
            for (int i = 0; i < e->ndtc; i++) {
                if (!(e->dtc_status[i] & q[2])) continue;
                r[o++] = (uint8_t)(e->dtc[i] >> 16);
                r[o++] = (uint8_t)(e->dtc[i] >> 8);
                r[o++] = (uint8_t)e->dtc[i];
                r[o++] = e->dtc_status[i];
            }
        } else {
            return nrc(e, sid, 0x12);
        }
        break;
    case 0x14:
        if (n < 4) return nrc(e, sid, 0x13);
        e->ndtc = 0;
        e->npending = 0;
        if (e->kind == SIM_ECU_ENGINE) v->mil = false;
        if (e->kind == SIM_ECU_ABS) v->cfg.abs_fault = false;
        v->clears++;
        break;
    case 0x27: {
        if (e->kind != SIM_ECU_EPB) return nrc(e, sid, 0x11);
        if (n < 2) return nrc(e, sid, 0x13);
        if (!session_ok(e, sid)) return;
        if (q[1] == 0x01) {
            e->seed = vrnd(v) | 1u;
            e->seed_issued = true;
            r[o++] = 0x01;
            ca_wr_u32le(r + o, 0);
            r[o++] = (uint8_t)(e->seed >> 24); r[o++] = (uint8_t)(e->seed >> 16);
            r[o++] = (uint8_t)(e->seed >> 8); r[o++] = (uint8_t)e->seed;
        } else if (q[1] == 0x02) {
            if (n < 6) return nrc(e, sid, 0x13);
            if (!e->seed_issued) return nrc(e, sid, 0x24);
            uint32_t key = ca_rd_u32be(q + 2);
            e->seed_issued = false;
            if (key != sim_epb_key(e->seed)) return nrc(e, sid, 0x35);
            e->unlocked = true;
            r[o++] = 0x02;
        } else {
            return nrc(e, sid, 0x12);
        }
        break;
    }
    case 0x31: {
        if (n < 4) return nrc(e, sid, 0x13);
        uint8_t sub = q[1];
        uint16_t rid = (uint16_t)((q[2] << 8) | q[3]);
        r[o++] = sub; r[o++] = q[2]; r[o++] = q[3];
        if (e->kind == SIM_ECU_ABS && rid == 0x0200) {
            if (!session_ok(e, sid)) return;
            if (sub == 0x01) {
                if (n < 5 || q[4] < 1 || q[4] > 4) return nrc(e, sid, 0x31);
                v->bleed_active = true;
                v->bleed_wheel = q[4];
                v->bleed_until = v->now + 2500000u;
                /* response pending first, positive response after 150 ms */
                memcpy(e->def_buf, r, o);
                e->def_len = o;
                e->def_at = v->now + 150000u;
                e->def_pending = true;
                return nrc(e, sid, 0x78);
            } else if (sub == 0x03) {
                bool running = v->bleed_active && v->now < v->bleed_until;
                if (v->bleed_active && !running) {
                    v->bleed_mask |= (uint8_t)(1u << (v->bleed_wheel - 1));
                    v->bleed_active = false;
                }
                r[o++] = running ? 0x01 : 0x00;
            } else if (sub == 0x02) {
                v->bleed_active = false;
            } else {
                return nrc(e, sid, 0x12);
            }
            break;
        }
        if (e->kind == SIM_ECU_EPB && (rid == 0x0301 || rid == 0x0302)) {
            if (!session_ok(e, sid)) return;
            if (sub == 0x01) {
                if (!e->unlocked) return nrc(e, sid, 0x33);
                v->epb_op = rid == 0x0301 ? 1 : 2;
                v->epb_until = v->now + 3000000u;
            } else if (sub == 0x03) {
                bool running = v->epb_op && v->now < v->epb_until;
                if (v->epb_op && !running) {
                    v->epb_service = v->epb_op == 1;
                    v->epb_op = 0;
                }
                r[o++] = running ? 0x01 : 0x00;
            } else {
                return nrc(e, sid, 0x12);
            }
            break;
        }
        return nrc(e, sid, 0x31);
    }
    default:
        if (!functional) nrc(e, sid, 0x11);
        return;
    }
    reply(e, r, o);
}

static void ecu_request(ecu_t *e, const uint8_t *q, uint32_t n, bool functional) {
    if (!n) return;
    e->requests++;
    if (e->veh->cfg.sgw && !e->obd) {
        /* Security gateway (SGW) blocks direct UDS access to non-OBD modules from the OBD port. */
        if (!functional) nrc(e, q[0], 0x33);
        return;
    }
    bool obd_sid = q[0] >= 0x01 && q[0] <= 0x0A;
    if (obd_sid) {
        if (e->obd) obd_request(e, q, n, functional);
        else if (!functional) nrc(e, q[0], 0x11);
        return;
    }
    if (functional && !(q[0] == 0x3E || q[0] == 0x10)) return;
    uds_request(e, q, n, functional);
}

static void ecu_on_rx(void *ctx, isotp_link_t *l, const uint8_t *d, uint32_t n) {
    (void)l;
    ecu_request(ctx, d, n, false);
}

static void veh_rx(swnode_t *nd, const ca_frame_t *f, uint64_t t) {
    sim_vehicle_t *v = nd->owner;
    v->now = CA_MAX(v->now, t);
    if (f->id == v->func_id && ((f->flags & CA_F_EXT) != 0) == v->cfg.ext29 && f->len >= 2) {
        uint32_t len = f->data[0] & 0x0F, off = 1;
        if ((f->data[0] >> 4) != 0) return; /* functional requests are single frames */
        if (len == 0 && f->len > 2) {
            len = f->data[1];
            off = 2;
        }
        if (!len || len + off > f->len) return;
        for (int i = 0; i < SIM_ECU_COUNT; i++)
            if (v->ecu[i].obd || f->data[off] == 0x3E) ecu_request(&v->ecu[i], f->data + off, len, true);
        return;
    }
    for (int i = 0; i < SIM_ECU_COUNT; i++) isotp_on_frame(&v->ecu[i].link, f, v->now);
}

static void add_dtc(ecu_t *e, uint32_t dtc3, uint8_t status) {
    if (e->ndtc < 8) {
        e->dtc[e->ndtc] = dtc3;
        e->dtc_status[e->ndtc++] = status;
    }
}

static void bc_add(sim_vehicle_t *v, uint32_t id, uint16_t period, uint8_t len, bool fd) {
    if (v->nbc >= (int)CA_ARRAY_SIZE(v->bc)) return;
    bcast_t *b = &v->bc[v->nbc++];
    b->id = id;
    b->period_ms = period;
    b->len = len;
    b->fd = fd;
    b->next = v->now + (uint64_t)(vrnd(v) % period) * 1000u;
}

sim_vehicle_t *sim_vehicle_create(vbus_t *bus, const sim_vehicle_cfg_t *cfg) {
    sim_vehicle_t *v = ca_big_alloc(sizeof *v);
    if (!v) return NULL;
    v->cfg = *cfg;
    v->bus = bus;
    v->rng = 0xC0FFEEu;
    v->fuel = 62.0;
    v->coolant = 20.0;
    v->oil_life = 15;
    v->now = v->t0 = ca_now_us();
    snprintf(v->vin, sizeof v->vin, "%s", cfg->ext29 ? "1FUJGLDR9CLSIM029" : "1HGCM82633ASIM001");
    v->func_id = sim_func_addr(cfg->ext29);
    swnode_init(&v->node, bus, "vehicle", v);
    v->node.node.peers_ack = true;
    v->node.node.nominal_bps = cfg->nominal_bps;
    v->node.node.data_bps = cfg->data_bps ? cfg->data_bps : cfg->nominal_bps;
    v->node.on_rx = veh_rx;
    for (int i = 0; i < SIM_ECU_COUNT; i++) {
        ecu_t *e = &v->ecu[i];
        e->kind = i;
        e->veh = v;
        e->session = 1;
        e->obd = k_ecus[i].obd;
        sim_ecu_addr(i, cfg->ext29, &e->req, &e->resp);
        isotp_cfg_t ic;
        isotp_cfg_default(&ic, e->resp, e->req, cfg->ext29);
        if (cfg->fd && (i == SIM_ECU_ENGINE)) {
            ic.fd = true;
            ic.brs = true;
            ic.tx_dl = 64;
        }
        e->link.send = ecu_send_frame;
        e->link.on_rx = ecu_on_rx;
        e->link.ctx = e;
        isotp_init(&e->link, &ic, e->txb, sizeof e->txb, e->rxb, sizeof e->rxb);
    }
    /* stored faults */
    add_dtc(&v->ecu[SIM_ECU_ENGINE], 0x030100, 0x2F); /* P0301 cylinder 1 misfire */
    add_dtc(&v->ecu[SIM_ECU_ENGINE], 0x042000, 0x2F); /* P0420 catalyst efficiency */
    v->ecu[SIM_ECU_ENGINE].pending[v->ecu[SIM_ECU_ENGINE].npending++] = 0x017100; /* P0171 */
    v->ecu[SIM_ECU_ENGINE].permanent[v->ecu[SIM_ECU_ENGINE].nperm++] = 0x042000;
    v->mil = true;
    add_dtc(&v->ecu[SIM_ECU_BCM], 0x900011, 0x09);    /* B1000-11 */
    add_dtc(&v->ecu[SIM_ECU_SRS], 0x800113, 0x08);    /* B0001-13 */
    if (cfg->abs_fault) add_dtc(&v->ecu[SIM_ECU_ABS], 0x403500, 0x2F); /* C0035 wheel speed LF */
    if (cfg->broadcast) {
        static const uint16_t periods[8] = {10, 20, 50, 100, 100, 200, 500, 1000};
        for (int i = 0; i < 56; i++) {
            uint32_t id = 0x0A0u + (uint32_t)i * 17u;
            bool fd = cfg->fd && (i % 7 == 3);
            bc_add(v, id, periods[i % 8], fd ? (i % 2 ? 64 : 32) : 8, fd);
        }
    }
    return v;
}

void sim_vehicle_destroy(sim_vehicle_t *v) {
    if (!v) return;
    if (v->bus) vbus_detach(v->bus, &v->node.node);
    ca_big_free(v);
}

static void bc_fill(sim_vehicle_t *v, bcast_t *b, ca_frame_t *f) {
    memset(f, 0, sizeof *f);
    f->id = b->id;
    f->len = b->len;
    if (b->fd) f->flags |= CA_F_FDF | CA_F_BRS;
    b->ctr++;
    uint32_t rpm = (uint32_t)v->rpm, spd = (uint32_t)(v->speed * 100);
    for (int i = 0; i < b->len; i++) f->data[i] = (uint8_t)(b->id * 31u + (uint32_t)i * 7u);
    f->data[0] = (uint8_t)(b->ctr & 0x0F);
    switch (b->id % 5) {
    case 0: f->data[1] = (uint8_t)(rpm >> 8); f->data[2] = (uint8_t)rpm; break;
    case 1: f->data[2] = (uint8_t)(spd >> 8); f->data[3] = (uint8_t)spd; break;
    case 2: f->data[4] = (uint8_t)(v->coolant + 40); break;
    case 3: f->data[5] = (uint8_t)(vrnd(v) & 0x03); break; /* noisy bits */
    default: break;
    }
    uint8_t x = 0;
    for (int i = 0; i < b->len - 1; i++) x ^= f->data[i];
    f->data[b->len - 1] = x;
}

void sim_vehicle_step(sim_vehicle_t *v, uint64_t now) {
    if (now < v->now) return; /* never step backwards */
    double dt = (double)(now - v->now) / 1e6;
    if (dt > 1.0) dt = 1.0;
    v->now = now;
    v->node.now = now;
    double t = (double)(now - v->t0) / 1e6;
    if (v->cfg.driving) {
        v->speed = 55.0 + 45.0 * sin(t / 20.0);
        if (v->speed < 0) v->speed = 0;
    } else {
        v->speed = 0;
    }
    v->rpm = 750.0 + v->speed * 28.0 + 15.0 * sin(t * 3.0);
    if (v->coolant < 90.0) v->coolant += dt * 0.6;
    if (v->coolant > 90.0) v->coolant = 90.0;
    if (v->cfg.broadcast) {
        for (int i = 0; i < v->nbc; i++) {
            bcast_t *b = &v->bc[i];
            if (now < b->next) continue;
            b->next += (uint64_t)b->period_ms * 1000u;
            if (b->next < now) b->next = now + (uint64_t)b->period_ms * 1000u;
            ca_frame_t f;
            bc_fill(v, b, &f);
            swnode_send(&v->node, &f);
        }
    }
    for (int i = 0; i < SIM_ECU_COUNT; i++) {
        ecu_t *e = &v->ecu[i];
        if (e->def_pending && now >= e->def_at && !isotp_busy(&e->link)) {
            e->def_pending = false;
            isotp_send(&e->link, e->def_buf, e->def_len, now);
        }
        if (e->session != 1 && now > e->s3_deadline) {
            e->session = 1;
            e->unlocked = false;
        }
        isotp_poll(&e->link, now);
    }
}

int sim_vehicle_state(const sim_vehicle_t *v, char *buf, size_t cap) {
    return snprintf(buf, cap,
                    "bleed_mask=%u;bleed_active=%d;epb_service=%d;epb_busy=%d;oil_life=%d;oil_reset=%d;mil=%d;"
                    "clears=%u;resets=%u;engine_dtcs=%d;abs_dtcs=%d;speed=%.0f;rpm=%.0f;sgw=%d",
                    v->bleed_mask, v->bleed_active, v->epb_service, v->epb_op != 0, v->oil_life, v->oil_reset, v->mil,
                    (unsigned)v->clears, (unsigned)v->resets, v->ecu[SIM_ECU_ENGINE].ndtc, v->ecu[SIM_ECU_ABS].ndtc,
                    v->speed, v->rpm, v->cfg.sgw);
}

const char *sim_vehicle_vin(const sim_vehicle_t *v) { return v->vin; }
