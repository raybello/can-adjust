#include <stdio.h>

#include "ca/diag.h"

#define TAG "diag"

/* ---------------------------------------------------------------- ids */
uint32_t diag_req_for_resp(uint32_t rx, bool ext) {
    if (ext) return 0x18DA0000u | ((rx & 0xFF) << 8) | ((rx >> 8) & 0xFF);
    return rx - 8u;
}

uint32_t diag_resp_for_req(uint32_t tx, bool ext) {
    if (ext) return 0x18DA0000u | ((tx & 0xFF) << 8) | ((tx >> 8) & 0xFF);
    return tx + 8u;
}

bool diag_is_diag_id(uint32_t id, bool ext) {
    if (ext) return (id & 0x1FFE0000u) == 0x18DA0000u || (id & 0x1FFF0000u) == 0x18DB0000u;
    return id >= 0x700 && id <= 0x7FF;
}

/* ---------------------------------------------------------------- client */
static int link_send(void *ctx, const ca_frame_t *f) {
    diag_client_t *c = ctx;
    return c->send(c->send_ctx, f);
}

static void store_resp(diag_client_t *c, uint32_t rx_id, const uint8_t *d, uint32_t n) {
    if (c->nresp >= DIAG_MAX_RESP || c->resp_used + n > DIAG_RESP_BUF) return;
    diag_resp_t *r = &c->resp[c->nresp++];
    r->rx_id = rx_id;
    r->len = n;
    r->off = c->resp_used;
    memcpy(c->resp_buf + c->resp_used, d, n);
    c->resp_used += n;
}

static void finish(diag_client_t *c, int status) {
    c->state = DIAG_IDLE;
    if (c->done) c->done(c->done_ctx, c, status);
}

static void on_phys_rx(void *ctx, isotp_link_t *l, const uint8_t *d, uint32_t n) {
    diag_client_t *c = ctx;
    (void)l;
    if (c->state != DIAG_WAIT_PHYS) return;
    if (n >= 3 && d[0] == 0x7F && d[2] == 0x78) {
        c->pending_count++;
        c->deadline = c->now + (uint64_t)c->p2star_ms * 1000u;
        return;
    }
    store_resp(c, c->rx_id, d, n);
    finish(c, CA_OK);
}

static void on_phys_ff(void *ctx, isotp_link_t *l, uint32_t total) {
    diag_client_t *c = ctx;
    (void)l;
    (void)total;
    /* segmented answer in progress: N_Cr governs from here */
    c->deadline = c->now + 2000000u;
}

static void on_func_rx(void *ctx, isotp_link_t *l, const uint8_t *d, uint32_t n) {
    diag_client_t *c = ctx;
    if (c->state != DIAG_COLLECT_FUNC) return;
    if (n >= 3 && d[0] == 0x7F && d[2] == 0x78) {
        c->deadline = c->now + (uint64_t)c->p2star_ms * 1000u;
        return;
    }
    store_resp(c, l->cfg.rx_id, d, n);
    c->deadline = CA_MAX(c->deadline, c->now + (uint64_t)c->func_window_ms * 1000u / 2u);
}

static void on_func_ff(void *ctx, isotp_link_t *l, uint32_t total) {
    /* nothing: diag_poll() keeps the collection open while any responder is
     * mid-reassembly, and N_Cr bounds that */
    (void)ctx;
    (void)l;
    (void)total;
}

int diag_client_init(diag_client_t *c, diag_send_fn send, void *ctx) {
    memset(c, 0, sizeof *c);
    c->send = send;
    c->send_ctx = ctx;
    c->pad = 0xCC;
    c->p2_ms = 150;
    c->p2star_ms = 5000;
    c->func_window_ms = 150;
    c->tx_buf = ca_big_alloc(DIAG_MSG_MAX);
    c->rx_bufs = ca_big_alloc((size_t)DIAG_MSG_MAX * (DIAG_MAX_RESP + 1));
    c->resp_buf = ca_big_alloc(DIAG_RESP_BUF);
    if (!c->tx_buf || !c->rx_bufs || !c->resp_buf) return CA_ERR_NO_SPACE;
    return CA_OK;
}

void diag_client_deinit(diag_client_t *c) {
    ca_big_free(c->tx_buf);
    ca_big_free(c->rx_bufs);
    ca_big_free(c->resp_buf);
    memset(c, 0, sizeof *c);
}

static void link_setup(diag_client_t *c, isotp_link_t *l, uint32_t tx, uint32_t rx, bool ext, uint8_t *rxb, bool func) {
    isotp_cfg_t cfg;
    isotp_cfg_default(&cfg, tx, rx, ext);
    cfg.fd = c->fd;
    cfg.brs = c->fd;
    cfg.tx_dl = c->fd ? 64 : 8;
    cfg.pad_byte = c->pad;
    l->send = link_send;
    l->ctx = c;
    l->on_rx = func ? on_func_rx : on_phys_rx;
    l->on_rx_ff = func ? on_func_ff : on_phys_ff;
    l->on_tx_done = NULL;
    l->on_rx_error = NULL;
    isotp_init(l, &cfg, c->tx_buf, DIAG_MSG_MAX, rxb, DIAG_MSG_MAX);
}

static void reset_results(diag_client_t *c) {
    c->nresp = 0;
    c->resp_used = 0;
    c->nlinks = 0;
    c->pending_count = 0;
}

int diag_request_phys(diag_client_t *c, uint32_t tx, uint32_t rx, bool ext, const uint8_t *req, uint32_t len) {
    if (c->state != DIAG_IDLE) return CA_ERR_BUSY;
    if (!len || len > DIAG_MSG_MAX) return CA_ERR_INVALID;
    reset_results(c);
    c->ext = ext;
    c->tx_id = tx;
    c->rx_id = rx;
    link_setup(c, &c->phys, tx, rx, ext, c->rx_bufs, false);
    c->state = DIAG_WAIT_PHYS;
    c->deadline = c->now + (uint64_t)c->p2_ms * 1000u;
    int r = isotp_send(&c->phys, req, len, c->now);
    if (r) {
        c->state = DIAG_IDLE;
        return r;
    }
    if (c->tp_on && c->tp_id == tx) c->tp_next = c->now + (uint64_t)c->tp_interval_ms * 1000u;
    return CA_OK;
}

int diag_request_func(diag_client_t *c, bool ext, const uint8_t *req, uint32_t len) {
    if (c->state != DIAG_IDLE) return CA_ERR_BUSY;
    if (!len || len > 7) return CA_ERR_INVALID; /* functional requests are single frames */
    reset_results(c);
    c->ext = ext;
    c->func_id = ext ? 0x18DB33F1u : 0x7DFu;
    ca_frame_t f = {0};
    f.id = c->func_id;
    if (ext) f.flags |= CA_F_EXT;
    f.len = 8;
    memset(f.data, c->pad, 8);
    f.data[0] = (uint8_t)len;
    memcpy(f.data + 1, req, len);
    int r = c->send(c->send_ctx, &f);
    if (r && r != CA_ERR_AGAIN) return r;
    c->state = DIAG_COLLECT_FUNC;
    c->deadline = c->now + (uint64_t)c->func_window_ms * 1000u;
    return CA_OK;
}

void diag_abort(diag_client_t *c) {
    c->state = DIAG_IDLE;
    isotp_reset(&c->phys);
    for (int i = 0; i < c->nlinks; i++) isotp_reset(&c->resp_links[i]);
}

bool diag_busy(const diag_client_t *c) { return c->state != DIAG_IDLE; }

static bool func_responder(const diag_client_t *c, const ca_frame_t *f) {
    bool ext = f->flags & CA_F_EXT;
    if (ext != c->ext) return false;
    if (ext) return (f->id & 0x1FFFFF00u) == 0x18DAF100u;
    return f->id >= 0x7E8 && f->id <= 0x7EF;
}

void diag_on_frame(diag_client_t *c, const ca_frame_t *f) {
    if (f->flags & CA_F_TX) return;
    if (c->state == DIAG_WAIT_PHYS) {
        isotp_on_frame(&c->phys, f, c->now);
    } else if (c->state == DIAG_COLLECT_FUNC && func_responder(c, f)) {
        int i;
        for (i = 0; i < c->nlinks; i++)
            if (c->resp_link_ids[i] == f->id) break;
        if (i == c->nlinks) {
            if (c->nlinks >= DIAG_MAX_RESP) return;
            c->resp_link_ids[i] = f->id;
            link_setup(c, &c->resp_links[i], diag_req_for_resp(f->id, c->ext), f->id, c->ext,
                       c->rx_bufs + (size_t)DIAG_MSG_MAX * (size_t)(i + 1), true);
            c->nlinks++;
        }
        isotp_on_frame(&c->resp_links[i], f, c->now);
    }
}

void diag_tester_present(diag_client_t *c, bool on, uint32_t id, bool ext, uint32_t interval_ms, bool suppress) {
    c->tp_on = on;
    c->tp_id = id;
    c->tp_ext = ext;
    c->tp_interval_ms = interval_ms ? interval_ms : 2000;
    c->tp_suppress = suppress;
    c->tp_next = c->now + (uint64_t)c->tp_interval_ms * 1000u;
}

uint64_t diag_poll(diag_client_t *c, uint64_t now) {
    c->now = now;
    uint64_t next = UINT64_MAX;
    if (c->state == DIAG_WAIT_PHYS) {
        next = CA_MIN(next, isotp_poll(&c->phys, now));
        if (c->phys.rx_state == ISOTP_RX_CF) c->deadline = CA_MAX(c->deadline, c->phys.rx_deadline_us);
        if (c->state == DIAG_WAIT_PHYS && now >= c->deadline) finish(c, CA_ERR_TIMEOUT);
        else next = CA_MIN(next, c->deadline);
    } else if (c->state == DIAG_COLLECT_FUNC) {
        bool busy = false;
        for (int i = 0; i < c->nlinks; i++) {
            next = CA_MIN(next, isotp_poll(&c->resp_links[i], now));
            busy |= c->resp_links[i].rx_state == ISOTP_RX_CF;
        }
        if (now >= c->deadline && !busy) finish(c, c->nresp ? CA_OK : CA_ERR_TIMEOUT);
        else next = CA_MIN(next, CA_MAX(c->deadline, now + 1000));
    }
    if (c->tp_on && now >= c->tp_next) {
        if (c->state == DIAG_IDLE || c->tx_id != c->tp_id) {
            ca_frame_t f = {0};
            f.id = c->tp_id;
            if (c->tp_ext) f.flags |= CA_F_EXT;
            f.len = 8;
            memset(f.data, c->pad, 8);
            f.data[0] = 2;
            f.data[1] = 0x3E;
            f.data[2] = c->tp_suppress ? 0x80 : 0x00;
            c->send(c->send_ctx, &f);
        }
        c->tp_next = now + (uint64_t)c->tp_interval_ms * 1000u;
    }
    if (c->tp_on) next = CA_MIN(next, c->tp_next);
    return next;
}

const uint8_t *diag_resp_data(const diag_client_t *c, int i, uint32_t *len, uint32_t *rx_id) {
    if (i < 0 || i >= c->nresp) return NULL;
    if (len) *len = c->resp[i].len;
    if (rx_id) *rx_id = c->resp[i].rx_id;
    return c->resp_buf + c->resp[i].off;
}

/* ---------------------------------------------------------------- parsers */
void diag_dtc_format(uint32_t code, bool uds, char out[12]) {
    static const char k[4] = {'P', 'C', 'B', 'U'};
    uint32_t c16 = uds ? (code >> 8) & 0xFFFF : code & 0xFFFF;
    snprintf(out, 12, "%c%01X%03X", k[(c16 >> 14) & 3], (unsigned)((c16 >> 12) & 3), (unsigned)(c16 & 0xFFF));
    if (uds && (code & 0xFF)) snprintf(out + 5, 7, "-%02X", (unsigned)(code & 0xFF));
}

int diag_parse_obd_dtcs(const uint8_t *r, uint32_t n, uint32_t ecu, diag_dtc_t *out, int max) {
    if (n < 2 || (r[0] != 0x43 && r[0] != 0x47 && r[0] != 0x4A)) return 0;
    int cnt = 0;
    /* CAN format: 4x N then N pairs */
    uint32_t declared = r[1];
    for (uint32_t i = 2; i + 1 < n && (uint32_t)cnt < declared && cnt < max; i += 2) {
        uint16_t c = (uint16_t)((r[i] << 8) | r[i + 1]);
        if (!c) continue;
        out[cnt].code = c;
        out[cnt].status = 0;
        out[cnt].ecu = ecu;
        cnt++;
    }
    return cnt;
}

int diag_parse_uds_dtcs(const uint8_t *r, uint32_t n, uint32_t ecu, diag_dtc_t *out, int max) {
    if (n < 3 || r[0] != 0x59 || r[1] != 0x02) return 0;
    int cnt = 0;
    for (uint32_t i = 3; i + 3 < n + 0 && cnt < max; i += 4) {
        out[cnt].code = ((uint32_t)r[i] << 16) | ((uint32_t)r[i + 1] << 8) | r[i + 2];
        out[cnt].status = r[i + 3];
        out[cnt].ecu = ecu;
        cnt++;
    }
    return cnt;
}

static int copy_vin(const uint8_t *p, char vin[18]) {
    for (int i = 0; i < 17; i++) {
        char ch = (char)p[i];
        if (ch < '0' || ch > 'Z') return CA_ERR_INVALID;
        vin[i] = ch;
    }
    vin[17] = 0;
    return CA_OK;
}

int diag_parse_vin(const uint8_t *r, uint32_t n, char vin[18]) {
    if (n < 20 || r[0] != 0x49 || r[1] != 0x02) return CA_ERR_INVALID;
    return copy_vin(r + n - 17, vin);
}

int diag_parse_uds_vin(const uint8_t *r, uint32_t n, char vin[18]) {
    if (n < 20 || r[0] != 0x62 || r[1] != 0xF1 || r[2] != 0x90) return CA_ERR_INVALID;
    return copy_vin(r + 3, vin);
}

int diag_obd_pid_bytes(uint8_t pid) {
    if (pid % 0x20 == 0) return 4;
    switch (pid) {
    case 0x01: case 0x41: return 4;
    case 0x02: case 0x0C: case 0x10: case 0x14: case 0x15: case 0x16: case 0x17: case 0x18: case 0x19: case 0x1A:
    case 0x1B: case 0x1F: case 0x21: case 0x22: case 0x23: case 0x31: case 0x3C: case 0x3D: case 0x3E: case 0x3F:
    case 0x42: case 0x43: case 0x44: case 0x4D: case 0x4E: case 0x53: case 0x54: case 0x59: case 0x5D: case 0x5E:
        return 2;
    case 0x03: return 2;
    case 0x24: case 0x25: case 0x26: case 0x27: case 0x28: case 0x29: case 0x2A: case 0x2B: case 0x34: case 0x35:
    case 0x36: case 0x37: case 0x38: case 0x39: case 0x3A: case 0x3B: case 0x4F: case 0x50:
        return 4;
    case 0x13: case 0x1D: case 0x1E: return 1;
    default: return 1;
    }
}

const uint8_t *diag_parse_pid(const uint8_t *r, uint32_t n, uint8_t pid, uint32_t *len) {
    if (n < 2 || r[0] != 0x41) return NULL;
    uint32_t i = 1;
    while (i < n) {
        uint8_t p = r[i];
        uint32_t k = (uint32_t)diag_obd_pid_bytes(p);
        if (i + 1 + k > n) k = n - i - 1;
        if (p == pid) {
            *len = k;
            return r + i + 1;
        }
        i += 1 + k;
    }
    return NULL;
}

const char *diag_nrc_str(uint8_t nrc) {
    switch (nrc) {
    case 0x10: return "general reject";
    case 0x11: return "service not supported";
    case 0x12: return "sub-function not supported";
    case 0x13: return "incorrect message length";
    case 0x14: return "response too long";
    case 0x21: return "busy, repeat request";
    case 0x22: return "conditions not correct";
    case 0x24: return "request sequence error";
    case 0x31: return "request out of range";
    case 0x33: return "security access denied";
    case 0x35: return "invalid key";
    case 0x36: return "exceeded number of attempts";
    case 0x37: return "required time delay not expired";
    case 0x72: return "general programming failure";
    case 0x78: return "response pending";
    case 0x7E: return "sub-function not supported in active session";
    case 0x7F: return "service not supported in active session";
    default: return "negative response";
    }
}
