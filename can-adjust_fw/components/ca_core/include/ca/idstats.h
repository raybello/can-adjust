/*
 * Per-identifier statistics (heat map source): count, rate, last payload,
 * changed-byte mask since last report, dirty tracking for delta snapshots.
 */
#pragma once
#include "ca/common.h"

#define IDSTATS_CAP 1024 /* power of two */

typedef struct {
    uint32_t key; /* 0 = empty; bus<<30 | ext<<29 | id, +1 so 0 stays free */
    uint32_t count;
    uint32_t window_count;
    uint32_t rate_x10;   /* frames per second x10 */
    uint64_t last_ts;
    uint64_t change_mask; /* bit i = byte i changed since last report */
    uint8_t len, flags;
    bool dirty;
    uint8_t data[64];
} idstat_t;

typedef struct {
    idstat_t *tab;
    uint32_t used;
    uint32_t overflow;
    uint64_t window_start;
} idstats_t;

int idstats_init(idstats_t *s);
void idstats_deinit(idstats_t *s);
void idstats_clear(idstats_t *s);
void idstats_update(idstats_t *s, const ca_frame_t *f);
void idstats_tick(idstats_t *s, uint64_t now); /* call ~1 Hz: computes rates */
/* Copy dirty (or all, when full) entries; clears dirty/change flags of copied entries.
 * *cursor allows resuming across calls; returns number copied. */
int idstats_collect(idstats_t *s, idstat_t *out, int max, bool full, uint32_t *cursor);
static inline uint32_t idstats_key_bus(uint32_t key) { return ((key - 1) >> 30) & 1; }
static inline bool idstats_key_ext(uint32_t key) { return ((key - 1) >> 29) & 1; }
static inline uint32_t idstats_key_id(uint32_t key) { return (key - 1) & 0x1FFFFFFFu; }
