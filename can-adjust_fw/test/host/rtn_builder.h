/* Minimal RTN1 assembler for tests (the production compiler lives in @canadjust/core). */
#pragma once
#include "ca/rtn.h"

typedef struct {
    uint8_t code[8192];
    uint32_t clen;
    uint8_t pool[8192];
    uint32_t plen;
} rb_t;

static inline void rb_init(rb_t *b) { memset(b, 0, sizeof *b); }

static inline uint16_t rb_blob(rb_t *b, const void *d, uint16_t n) {
    uint16_t ref = (uint16_t)b->plen;
    ca_wr_u16le(b->pool + b->plen, n);
    memcpy(b->pool + b->plen + 2, d, n);
    b->plen += 2u + n;
    return ref;
}

static inline uint16_t rb_str(rb_t *b, const char *s) { return rb_blob(b, s, (uint16_t)strlen(s)); }

static inline uint16_t rb_pattern(rb_t *b, const uint8_t *bytes, const uint8_t *mask, uint16_t n) {
    uint8_t tmp[128];
    memcpy(tmp, bytes, n);
    memcpy(tmp + n, mask, n);
    return rb_blob(b, tmp, (uint16_t)(2 * n));
}

static inline uint32_t rb_pc(const rb_t *b) { return b->clen; }

static inline uint32_t rb_op(rb_t *b, uint8_t op, const uint8_t *o, uint8_t n) {
    uint32_t at = b->clen;
    b->code[b->clen++] = op;
    b->code[b->clen++] = n;
    if (n) memcpy(b->code + b->clen, o, n);
    b->clen += n;
    return at;
}

static inline void rb_patch16(rb_t *b, uint32_t at, uint32_t operand_off, uint16_t v) {
    ca_wr_u16le(b->code + at + 2 + operand_off, v);
}

static inline uint32_t rb_req(rb_t *b, uint32_t tx, uint32_t rx, uint8_t flags, uint16_t payload, uint16_t expect,
                              uint16_t timeout_ms, uint16_t fail) {
    uint8_t o[19];
    ca_wr_u32le(o, tx);
    ca_wr_u32le(o + 4, rx);
    o[8] = flags;
    ca_wr_u16le(o + 9, payload);
    ca_wr_u16le(o + 11, expect);
    ca_wr_u16le(o + 13, timeout_ms);
    ca_wr_u16le(o + 15, fail);
    o[17] = o[18] = 0;
    return rb_op(b, RTN_OP_REQ, o, 19);
}

static inline uint32_t rb_req_bytes(rb_t *b, uint32_t tx, uint32_t rx, const uint8_t *d, uint16_t n) {
    return rb_req(b, tx, rx, 0, rb_blob(b, d, n), RTN_REF_NONE, 0, RTN_REF_NONE);
}

static inline void rb_u32op(rb_t *b, uint8_t op, uint32_t v) {
    uint8_t o[4];
    ca_wr_u32le(o, v);
    rb_op(b, op, o, 4);
}

static inline void rb_cleanup(rb_t *b, uint32_t tx, uint32_t rx, bool ext) {
    uint8_t o[9];
    ca_wr_u32le(o, tx);
    ca_wr_u32le(o + 4, rx);
    o[8] = ext;
    rb_op(b, RTN_OP_CLEANUP, o, 9);
}

static inline void rb_tp(rb_t *b, uint32_t id, uint16_t interval) {
    uint8_t o[7];
    ca_wr_u32le(o, id);
    o[4] = 2; /* suppress */
    ca_wr_u16le(o + 5, interval);
    rb_op(b, RTN_OP_TP_START, o, 7);
}

static inline void rb_setvar(rb_t *b, uint8_t var, uint32_t v) {
    uint8_t o[5] = {var};
    ca_wr_u32le(o + 1, v);
    rb_op(b, RTN_OP_SET, o, 5);
}

static inline void rb_add(rb_t *b, uint8_t var, int32_t d) {
    uint8_t o[5] = {var};
    ca_wr_u32le(o + 1, (uint32_t)d);
    rb_op(b, RTN_OP_ADD, o, 5);
}

static inline uint32_t rb_jump_if(rb_t *b, uint8_t var, uint8_t cmp, uint32_t v, uint16_t target) {
    uint8_t o[8] = {var, cmp};
    ca_wr_u32le(o + 2, v);
    ca_wr_u16le(o + 6, target);
    return rb_op(b, RTN_OP_JUMP_IF, o, 8);
}

static inline uint32_t rb_progress(rb_t *b, uint8_t pct, const char *text) {
    uint8_t o[3] = {pct};
    ca_wr_u16le(o + 1, rb_str(b, text));
    return rb_op(b, RTN_OP_PROGRESS, o, 3);
}

static inline uint32_t rb_prompt(rb_t *b, const char *text, uint8_t var, int n, const char **choices) {
    uint8_t o[12];
    ca_wr_u16le(o, rb_str(b, text));
    o[2] = var;
    o[3] = (uint8_t)n;
    for (int i = 0; i < n; i++) ca_wr_u16le(o + 4 + 2 * i, rb_str(b, choices[i]));
    return rb_op(b, RTN_OP_PROMPT, o, (uint8_t)(4 + 2 * n));
}

static inline uint32_t rb_build(rb_t *b, uint8_t *out, uint32_t flags, uint8_t sys, const char *name, const char *vin) {
    uint16_t nref = rb_str(b, name);
    uint16_t vref = vin ? rb_str(b, vin) : RTN_REF_NONE;
    memset(out, 0, RTN_HDR_SIZE);
    memcpy(out, RTN_MAGIC, 4);
    ca_wr_u16le(out + 4, RTN_VERSION);
    ca_wr_u16le(out + 6, RTN_HDR_SIZE);
    ca_wr_u32le(out + 8, flags);
    for (int i = 0; i < 16; i++) out[12 + i] = (uint8_t)(0xA0 + i);
    out[28] = sys;
    ca_wr_u16le(out + 30, 300);
    ca_wr_u32le(out + 32, RTN_HDR_SIZE);
    ca_wr_u32le(out + 36, b->clen);
    ca_wr_u32le(out + 40, RTN_HDR_SIZE + b->clen);
    ca_wr_u32le(out + 44, b->plen);
    ca_wr_u16le(out + 48, nref);
    ca_wr_u16le(out + 50, vref);
    ca_wr_u16le(out + 52, 4);
    memcpy(out + RTN_HDR_SIZE, b->code, b->clen);
    memcpy(out + RTN_HDR_SIZE + b->clen, b->pool, b->plen);
    uint32_t len = RTN_HDR_SIZE + b->clen + b->plen;
    rtn_seal(out, len);
    return len;
}
