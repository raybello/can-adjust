/*
 * Single-producer / single-consumer ring of fixed-size items.
 * Lock-free (C11 atomics). The producer never blocks: when full, the item is
 * dropped and the drop counter increments.
 */
#pragma once
#include <stdatomic.h>
#include "ca/common.h"

typedef struct {
    uint8_t *buf;
    uint32_t item_size;
    uint32_t cap; /* power of two */
    _Atomic uint32_t head; /* written by producer */
    _Atomic uint32_t tail; /* written by consumer */
    _Atomic uint32_t dropped;
} ca_ring_t;

int ca_ring_init(ca_ring_t *r, uint32_t item_size, uint32_t cap_pow2);
void ca_ring_deinit(ca_ring_t *r);
bool ca_ring_push(ca_ring_t *r, const void *item);
bool ca_ring_pop(ca_ring_t *r, void *item);
const void *ca_ring_peek(ca_ring_t *r);
void ca_ring_drop_one(ca_ring_t *r);
uint32_t ca_ring_count(const ca_ring_t *r);
uint32_t ca_ring_take_dropped(ca_ring_t *r);
void ca_ring_clear(ca_ring_t *r); /* consumer side */

/* Thread-safe multi-producer queue of variable-size messages (mutex). */
typedef struct {
    ca_mutex_t *mu;
    uint8_t *buf;
    uint32_t cap, head, tail, used;
    uint32_t dropped;
} ca_msgq_t;

int ca_msgq_init(ca_msgq_t *q, uint32_t bytes);
void ca_msgq_deinit(ca_msgq_t *q);
bool ca_msgq_push(ca_msgq_t *q, const void *msg, uint32_t len);
/* Returns length of message popped into out (<= cap) or 0 if empty; -1 if out too small. */
int ca_msgq_pop(ca_msgq_t *q, void *out, uint32_t cap);
