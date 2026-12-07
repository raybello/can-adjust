#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

#include "ca/common.h"
#include "ca/ring.h"

const char *ca_err_str(int err) {
    switch (err) {
    case CA_OK: return "ok";
    case CA_ERR: return "error";
    case CA_ERR_INVALID: return "invalid";
    case CA_ERR_STATE: return "bad state";
    case CA_ERR_BUSY: return "busy";
    case CA_ERR_NOT_FOUND: return "not found";
    case CA_ERR_NO_SPACE: return "no space";
    case CA_ERR_AUTH: return "auth";
    case CA_ERR_NOT_PAIRING: return "pairing closed";
    case CA_ERR_TIMEOUT: return "timeout";
    case CA_ERR_UNSUPPORTED: return "unsupported";
    case CA_ERR_BUS: return "bus error";
    case CA_ERR_NRC: return "negative response";
    case CA_ERR_IO: return "io";
    case CA_ERR_AGAIN: return "again";
    case CA_ERR_CRC: return "crc";
    default: return "?";
    }
}

/* ---------------------------------------------------------------- DLC/len */
static const uint8_t k_dlc_len[16] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 12, 16, 20, 24, 32, 48, 64};

uint8_t ca_dlc_to_len(uint8_t dlc) { return k_dlc_len[dlc & 0xF]; }

uint8_t ca_len_to_dlc(uint8_t len) {
    for (uint8_t d = 0; d < 16; d++)
        if (k_dlc_len[d] >= len) return d;
    return 15;
}

uint8_t ca_fd_round_len(uint8_t len) { return ca_dlc_to_len(ca_len_to_dlc(len)); }

uint32_t ca_frame_duration_us(const ca_frame_t *f, uint32_t nbps, uint32_t dbps) {
    if (nbps == 0) nbps = 500000;
    if (dbps == 0) dbps = nbps;
    bool ext = f->flags & CA_F_EXT;
    if (!(f->flags & CA_F_FDF)) {
        /* SOF..CRC are stuffable; ~ +1 stuff bit per 5 worst case, use ~ +1 per 8 typical */
        uint32_t stuffable = (ext ? 54u : 34u) + 8u * f->len;
        uint32_t bits = stuffable + stuffable / 8u + 13u /* CRC del, ACK, EOF, IFS */;
        return (uint32_t)(((uint64_t)bits * 1000000u + nbps - 1) / nbps);
    }
    /* FD: arbitration phase at nominal, data phase (from BRS) at data rate if BRS */
    uint32_t arb = (ext ? 33u : 14u) + 3u;
    uint32_t crc = f->len > 16 ? 21u : 17u;
    uint32_t data_bits = 1u + 4u /*DLC*/ + 8u * f->len + 4u /*stuff count*/ + crc + crc / 4u;
    data_bits += (8u * f->len) / 8u; /* dynamic stuffing estimate */
    uint32_t tail = 2u + 7u + 3u;
    uint32_t rate = (f->flags & CA_F_BRS) ? dbps : nbps;
    uint64_t ns = (uint64_t)(arb + tail) * 1000000000ull / nbps + (uint64_t)data_bits * 1000000000ull / rate;
    return (uint32_t)((ns + 999) / 1000);
}

/* ------------------------------------------------------------------ clock */
static ca_clock_fn s_clock_fn;
static void *s_clock_ctx;

void ca_clock_set(ca_clock_fn fn, void *ctx) {
    s_clock_fn = fn;
    s_clock_ctx = ctx;
}

uint64_t ca_now_us(void) { return s_clock_fn ? s_clock_fn(s_clock_ctx) : ca_platform_now_us(); }

/* -------------------------------------------------------------------- log */
#define CA_MAX_SINKS 4
static int s_log_level = CA_LOG_INFO;
static struct {
    ca_log_sink_fn fn;
    void *ctx;
} s_sinks[CA_MAX_SINKS];

void ca_log_set_level(int level) { s_log_level = level; }
int ca_log_get_level(void) { return s_log_level; }

void ca_log_add_sink(ca_log_sink_fn fn, void *ctx) {
    for (int i = 0; i < CA_MAX_SINKS; i++) {
        if (!s_sinks[i].fn) {
            s_sinks[i].fn = fn;
            s_sinks[i].ctx = ctx;
            return;
        }
    }
}

void ca_log_remove_sink(ca_log_sink_fn fn, void *ctx) {
    for (int i = 0; i < CA_MAX_SINKS; i++) {
        if (s_sinks[i].fn == fn && s_sinks[i].ctx == ctx) {
            s_sinks[i].fn = NULL;
            s_sinks[i].ctx = NULL;
        }
    }
}

void ca_log_write(int level, const char *tag, const char *fmt, ...) {
    if (level > s_log_level) return;
    char msg[192];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    ca_platform_log(level, tag, msg);
    for (int i = 0; i < CA_MAX_SINKS; i++)
        if (s_sinks[i].fn) s_sinks[i].fn(level, tag, msg, s_sinks[i].ctx);
}

/* ------------------------------------------------------------------- crc */
uint16_t ca_crc16_ccitt(const uint8_t *d, size_t n, uint16_t crc) {
    for (size_t i = 0; i < n; i++) {
        crc ^= (uint16_t)d[i] << 8;
        for (int b = 0; b < 8; b++) crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021) : (uint16_t)(crc << 1);
    }
    return crc;
}

uint16_t ca_crc16_mcp(const uint8_t *d, size_t n, uint16_t crc) {
    for (size_t i = 0; i < n; i++) {
        crc ^= (uint16_t)d[i] << 8;
        for (int b = 0; b < 8; b++) crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x8005) : (uint16_t)(crc << 1);
    }
    return crc;
}

uint32_t ca_crc32(const uint8_t *d, size_t n) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) {
        crc ^= d[i];
        for (int b = 0; b < 8; b++) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

/* ------------------------------------------------------------------- cobs */
int ca_cobs_encode(const uint8_t *in, size_t n, uint8_t *out, size_t cap) {
    size_t o = 1, code_pos = 0;
    uint8_t code = 1;
    if (cap < 1) return -1;
    for (size_t i = 0; i < n; i++) {
        if (in[i] == 0) {
            out[code_pos] = code;
            code = 1;
            code_pos = o++;
            if (o > cap) return -1;
        } else {
            if (o >= cap) return -1;
            out[o++] = in[i];
            if (++code == 0xFF) {
                out[code_pos] = code;
                code = 1;
                code_pos = o++;
                if (o > cap) return -1;
            }
        }
    }
    out[code_pos] = code;
    return (int)o;
}

int ca_cobs_decode(const uint8_t *in, size_t n, uint8_t *out, size_t cap) {
    size_t i = 0, o = 0;
    while (i < n) {
        uint8_t code = in[i++];
        if (code == 0) return -1;
        for (uint8_t k = 1; k < code; k++) {
            if (i >= n || o >= cap) return -1;
            out[o++] = in[i++];
        }
        if (code != 0xFF && i < n) {
            if (o >= cap) return -1;
            out[o++] = 0;
        }
    }
    return (int)o;
}

/* ------------------------------------------------------------------- ring */
int ca_ring_init(ca_ring_t *r, uint32_t item_size, uint32_t cap) {
    if (cap == 0 || (cap & (cap - 1))) return CA_ERR_INVALID;
    r->buf = ca_big_alloc((size_t)item_size * cap);
    if (!r->buf) return CA_ERR_NO_SPACE;
    r->item_size = item_size;
    r->cap = cap;
    atomic_store(&r->head, 0);
    atomic_store(&r->tail, 0);
    atomic_store(&r->dropped, 0);
    return CA_OK;
}

void ca_ring_deinit(ca_ring_t *r) {
    ca_big_free(r->buf);
    r->buf = NULL;
}

bool ca_ring_push(ca_ring_t *r, const void *item) {
    uint32_t h = atomic_load_explicit(&r->head, memory_order_relaxed);
    uint32_t t = atomic_load_explicit(&r->tail, memory_order_acquire);
    if (h - t >= r->cap) {
        atomic_fetch_add_explicit(&r->dropped, 1, memory_order_relaxed);
        return false;
    }
    memcpy(r->buf + (size_t)(h & (r->cap - 1)) * r->item_size, item, r->item_size);
    atomic_store_explicit(&r->head, h + 1, memory_order_release);
    return true;
}

const void *ca_ring_peek(ca_ring_t *r) {
    uint32_t t = atomic_load_explicit(&r->tail, memory_order_relaxed);
    uint32_t h = atomic_load_explicit(&r->head, memory_order_acquire);
    if (h == t) return NULL;
    return r->buf + (size_t)(t & (r->cap - 1)) * r->item_size;
}

void ca_ring_drop_one(ca_ring_t *r) {
    uint32_t t = atomic_load_explicit(&r->tail, memory_order_relaxed);
    atomic_store_explicit(&r->tail, t + 1, memory_order_release);
}

bool ca_ring_pop(ca_ring_t *r, void *item) {
    const void *p = ca_ring_peek(r);
    if (!p) return false;
    memcpy(item, p, r->item_size);
    ca_ring_drop_one(r);
    return true;
}

uint32_t ca_ring_count(const ca_ring_t *r) {
    return atomic_load((_Atomic uint32_t *)&r->head) - atomic_load((_Atomic uint32_t *)&r->tail);
}

uint32_t ca_ring_take_dropped(ca_ring_t *r) { return atomic_exchange(&r->dropped, 0); }

void ca_ring_clear(ca_ring_t *r) { atomic_store(&r->tail, atomic_load(&r->head)); }

/* ------------------------------------------------------------------ msgq */
int ca_msgq_init(ca_msgq_t *q, uint32_t bytes) {
    memset(q, 0, sizeof *q);
    q->buf = ca_big_alloc(bytes);
    q->mu = ca_mutex_create();
    if (!q->buf || !q->mu) return CA_ERR_NO_SPACE;
    q->cap = bytes;
    return CA_OK;
}

void ca_msgq_deinit(ca_msgq_t *q) {
    ca_big_free(q->buf);
    if (q->mu) ca_mutex_destroy(q->mu);
    memset(q, 0, sizeof *q);
}

static void msgq_put(ca_msgq_t *q, const uint8_t *src, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) {
        q->buf[q->head] = src[i];
        q->head = (q->head + 1) % q->cap;
    }
}

static void msgq_get(ca_msgq_t *q, uint8_t *dst, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) {
        if (dst) dst[i] = q->buf[q->tail];
        q->tail = (q->tail + 1) % q->cap;
    }
}

bool ca_msgq_push(ca_msgq_t *q, const void *msg, uint32_t len) {
    ca_mutex_lock(q->mu);
    bool ok = q->used + 4 + len <= q->cap;
    if (ok) {
        uint8_t hdr[4];
        ca_wr_u32le(hdr, len);
        msgq_put(q, hdr, 4);
        msgq_put(q, msg, len);
        q->used += 4 + len;
    } else {
        q->dropped++;
    }
    ca_mutex_unlock(q->mu);
    return ok;
}

int ca_msgq_pop(ca_msgq_t *q, void *out, uint32_t cap) {
    int r = 0;
    ca_mutex_lock(q->mu);
    if (q->used >= 4) {
        uint8_t hdr[4];
        uint32_t save = q->tail;
        msgq_get(q, hdr, 4);
        uint32_t len = ca_rd_u32le(hdr);
        if (len > cap) {
            q->tail = save;
            r = -1;
        } else {
            msgq_get(q, out, len);
            q->used -= 4 + len;
            r = (int)len;
        }
    }
    ca_mutex_unlock(q->mu);
    return r;
}
