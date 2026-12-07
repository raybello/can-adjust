/*
 * Simulated scan tool on the tool-side bus. Runs scripted diagnostic sessions
 * (read DTCs, clear, brake bleed, EPB service mode, oil reset) exactly as a
 * commodity scanner would: physical ISO-TP requests, functional OBD requests,
 * tester-present keep-alive, NRC 0x78 handling, polling loops, seed/key.
 */
#include <stdio.h>

#include "ca/sim.h"
#include "sim_internal.h"

#define TAG "simtool"
#define FUNC 0xFF

enum { OP_END = 0, OP_REQ, OP_POLL, OP_WAIT, OP_KEY, OP_TP_ON, OP_TP_OFF };

typedef struct {
    uint8_t op;
    uint8_t target; /* SIM_ECU_* or FUNC */
    uint8_t len;
    uint8_t data[7];
    uint8_t idx, val; /* POLL: stop when rsp[idx] == val */
    uint16_t ms;
    uint8_t max;
} tstep_t;

#define REQ(t, ...) {OP_REQ, t, sizeof((uint8_t[]){__VA_ARGS__}), {__VA_ARGS__}, 0, 0, 0, 0}
#define POLL(t, i, v, ms_, mx, ...) {OP_POLL, t, sizeof((uint8_t[]){__VA_ARGS__}), {__VA_ARGS__}, i, v, ms_, mx}
#define WAIT(ms_) {OP_WAIT, 0, 0, {0}, 0, 0, ms_, 0}

static const tstep_t k_read_dtcs[] = {
    REQ(FUNC, 0x01, 0x00), REQ(FUNC, 0x01, 0x01), REQ(FUNC, 0x03), REQ(SIM_ECU_ENGINE, 0x09, 0x02),
    REQ(SIM_ECU_ABS, 0x19, 0x02, 0xFF), REQ(SIM_ECU_BCM, 0x19, 0x02, 0xFF), {OP_END}};

static const tstep_t k_clear_dtcs[] = {REQ(FUNC, 0x04), REQ(SIM_ECU_ABS, 0x14, 0xFF, 0xFF, 0xFF), {OP_END}};

#define BLEED_WHEEL(w)                                                       \
    REQ(SIM_ECU_ABS, 0x31, 0x01, 0x02, 0x00, w),                             \
        POLL(SIM_ECU_ABS, 4, 0x00, 500, 20, 0x31, 0x03, 0x02, 0x00),         \
        REQ(SIM_ECU_ABS, 0x31, 0x02, 0x02, 0x00, w), WAIT(1500)

static const tstep_t k_brake_bleed[] = {REQ(SIM_ECU_ABS, 0x10, 0x03),
                                        {OP_TP_ON, SIM_ECU_ABS},
                                        BLEED_WHEEL(1),
                                        BLEED_WHEEL(2),
                                        BLEED_WHEEL(3),
                                        BLEED_WHEEL(4),
                                        {OP_TP_OFF},
                                        REQ(SIM_ECU_ABS, 0x10, 0x01),
                                        {OP_END}};

static const tstep_t k_epb[] = {REQ(SIM_ECU_EPB, 0x10, 0x03),
                                {OP_TP_ON, SIM_ECU_EPB},
                                REQ(SIM_ECU_EPB, 0x27, 0x01),
                                {OP_KEY, SIM_ECU_EPB},
                                REQ(SIM_ECU_EPB, 0x31, 0x01, 0x03, 0x01),
                                POLL(SIM_ECU_EPB, 4, 0x00, 500, 20, 0x31, 0x03, 0x03, 0x01),
                                {OP_TP_OFF},
                                REQ(SIM_ECU_EPB, 0x10, 0x01),
                                {OP_END}};

static const tstep_t k_oil[] = {REQ(SIM_ECU_BCM, 0x10, 0x03), REQ(SIM_ECU_BCM, 0x2E, 0x01, 0x01, 100),
                                REQ(SIM_ECU_BCM, 0x10, 0x01), {OP_END}};

struct sim_tool {
    swnode_t node;
    vbus_t *bus;
    bool ext29;
    isotp_link_t link;
    uint8_t txb[512], rxb[4096];
    int link_target;
    const tstep_t *script;
    sim_tool_script_t script_id;
    int pc;
    bool running, done, waiting;
    int result;
    uint64_t start_at, deadline, next_at;
    uint8_t rsp[4096];
    uint32_t rsp_len;
    bool have_rsp;
    int polls;
    int tp_target;
    uint64_t tp_next;
    uint64_t now;
};

const char *sim_tool_script_name(sim_tool_script_t s) {
    switch (s) {
    case SIM_TOOL_READ_DTCS: return "read_dtcs";
    case SIM_TOOL_CLEAR_DTCS: return "clear_dtcs";
    case SIM_TOOL_BRAKE_BLEED: return "brake_bleed";
    case SIM_TOOL_EPB_SERVICE: return "epb_service";
    case SIM_TOOL_OIL_RESET: return "oil_reset";
    default: return "none";
    }
}

static int tool_send(void *ctx, const ca_frame_t *f) {
    sim_tool_t *t = ctx;
    return swnode_send(&t->node, f);
}

static void tool_on_rsp(void *ctx, isotp_link_t *l, const uint8_t *d, uint32_t n) {
    sim_tool_t *t = ctx;
    (void)l;
    if (n >= 3 && d[0] == 0x7F && d[2] == 0x78) {
        t->deadline = t->now + 5000000u; /* response pending: P2* */
        return;
    }
    memcpy(t->rsp, d, CA_MIN(n, sizeof t->rsp));
    t->rsp_len = n;
    t->have_rsp = true;
}

static void tool_rx(swnode_t *nd, const ca_frame_t *f, uint64_t time) {
    sim_tool_t *t = nd->owner;
    t->now = CA_MAX(t->now, time);
    if (t->waiting && t->link_target == FUNC) {
        /* functional request: collect first single-frame response from any OBD ECU */
        uint32_t lo = t->ext29 ? 0x18DAF100u : 0x7E8u, hi = t->ext29 ? 0x18DAF1FFu : 0x7EFu;
        if (f->id >= lo && f->id <= hi && (f->data[0] >> 4) == 0 && !t->have_rsp) {
            uint32_t n = f->data[0] & 0xF;
            if (n && n < f->len) tool_on_rsp(t, NULL, f->data + 1, n);
        }
        return;
    }
    isotp_on_frame(&t->link, f, t->now);
}

static void bind(sim_tool_t *t, int target) {
    if (t->link_target == target) return;
    t->link_target = target;
    if (target == FUNC) return;
    uint32_t req, resp;
    sim_ecu_addr(target, t->ext29, &req, &resp);
    isotp_cfg_t c;
    isotp_cfg_default(&c, req, resp, t->ext29);
    c.pad_byte = 0x55;
    t->link.send = tool_send;
    t->link.on_rx = tool_on_rsp;
    t->link.ctx = t;
    isotp_init(&t->link, &c, t->txb, sizeof t->txb, t->rxb, sizeof t->rxb);
}

static void send_req(sim_tool_t *t, int target, const uint8_t *d, uint8_t n) {
    bind(t, target);
    t->have_rsp = false;
    t->waiting = true;
    t->deadline = t->now + 1000000u;
    if (target == FUNC) {
        ca_frame_t f = {0};
        f.id = sim_func_addr(t->ext29);
        if (t->ext29) f.flags |= CA_F_EXT;
        f.len = 8;
        memset(f.data, 0x55, 8);
        f.data[0] = n;
        memcpy(f.data + 1, d, n);
        swnode_send(&t->node, &f);
        t->deadline = t->now + 200000u; /* collect window */
    } else {
        isotp_send(&t->link, d, n, t->now);
    }
}

sim_tool_t *sim_tool_create(vbus_t *bus, uint32_t nbps, uint32_t dbps, bool ext29) {
    sim_tool_t *t = ca_big_alloc(sizeof *t);
    if (!t) return NULL;
    t->bus = bus;
    t->ext29 = ext29;
    t->link_target = -1;
    t->tp_target = -1;
    swnode_init(&t->node, bus, "scantool", t);
    t->node.node.nominal_bps = nbps;
    t->node.node.data_bps = dbps ? dbps : nbps;
    t->node.max_attempts = 16;
    t->node.on_rx = tool_rx;
    t->done = true;
    return t;
}

void sim_tool_destroy(sim_tool_t *t) {
    if (!t) return;
    vbus_detach(t->bus, &t->node.node);
    ca_big_free(t);
}

void sim_tool_start(sim_tool_t *t, sim_tool_script_t s, uint64_t at) {
    switch (s) {
    case SIM_TOOL_READ_DTCS: t->script = k_read_dtcs; break;
    case SIM_TOOL_CLEAR_DTCS: t->script = k_clear_dtcs; break;
    case SIM_TOOL_BRAKE_BLEED: t->script = k_brake_bleed; break;
    case SIM_TOOL_EPB_SERVICE: t->script = k_epb; break;
    case SIM_TOOL_OIL_RESET: t->script = k_oil; break;
    default: t->script = NULL; break;
    }
    t->script_id = s;
    t->pc = 0;
    t->running = t->script != NULL;
    t->done = !t->running;
    t->waiting = false;
    t->result = 0;
    t->start_at = at;
    t->next_at = at;
    t->tp_target = -1;
}

bool sim_tool_done(const sim_tool_t *t) { return t->done; }
int sim_tool_result(const sim_tool_t *t) { return t->result; }

static void finish(sim_tool_t *t, int result) {
    t->running = false;
    t->done = true;
    t->result = result;
    t->tp_target = -1;
    CA_LOGI(TAG, "script %s %s (step %d)", sim_tool_script_name(t->script_id), result ? "FAILED" : "complete", t->pc);
}

void sim_tool_step(sim_tool_t *t, uint64_t now) {
    t->now = now;
    t->node.now = now;
    if (t->link_target >= 0 && t->link_target != FUNC) isotp_poll(&t->link, now);
    if (!t->running || now < t->next_at) return;
    /* tester present keep-alive (suppressed response) */
    if (t->tp_target >= 0 && now >= t->tp_next && !t->waiting) {
        uint8_t tp[2] = {0x3E, 0x80};
        bind(t, t->tp_target);
        if (!isotp_busy(&t->link)) isotp_send(&t->link, tp, 2, now);
        t->tp_next = now + 2000000u;
    }
    const tstep_t *s = &t->script[t->pc];
    if (t->waiting) {
        if (t->have_rsp) {
            t->waiting = false;
            if (t->rsp[0] == 0x7F) {
                if (s->target == FUNC) {
                    t->pc++;
                    return;
                }
                finish(t, -(t->pc + 1));
                return;
            }
            if (s->op == OP_POLL && !(s->idx < t->rsp_len && t->rsp[s->idx] == s->val)) {
                if (++t->polls >= s->max) {
                    finish(t, -(t->pc + 1));
                    return;
                }
                t->next_at = now + (uint64_t)s->ms * 1000u;
                return;
            }
            t->polls = 0;
            t->pc++;
            t->next_at = now + 20000u; /* ~20 ms between requests, like a real tool */
        } else if (now >= t->deadline) {
            t->waiting = false;
            if (s->target == FUNC) t->pc++; /* functional: silence is acceptable */
            else finish(t, -(t->pc + 1));
        }
        return;
    }
    switch (s->op) {
    case OP_END: finish(t, 0); return;
    case OP_REQ:
    case OP_POLL: send_req(t, s->target, s->data, s->len); return;
    case OP_WAIT:
        t->next_at = now + (uint64_t)s->ms * 1000u;
        t->pc++;
        return;
    case OP_KEY: {
        if (t->rsp_len < 6 || t->rsp[0] != 0x67) {
            finish(t, -(t->pc + 1));
            return;
        }
        uint32_t key = sim_epb_key(ca_rd_u32be(t->rsp + 2));
        uint8_t q[6] = {0x27, 0x02, (uint8_t)(key >> 24), (uint8_t)(key >> 16), (uint8_t)(key >> 8), (uint8_t)key};
        send_req(t, s->target, q, 6);
        return;
    }
    case OP_TP_ON:
        t->tp_target = s->target;
        t->tp_next = now + 2000000u;
        t->pc++;
        return;
    case OP_TP_OFF:
        t->tp_target = -1;
        t->pc++;
        return;
    default: finish(t, -99); return;
    }
}
