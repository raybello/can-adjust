#include "ca/idstats.h"

int idstats_init(idstats_t *s) {
    memset(s, 0, sizeof *s);
    s->tab = ca_big_alloc(sizeof(idstat_t) * IDSTATS_CAP);
    return s->tab ? CA_OK : CA_ERR_NO_SPACE;
}

void idstats_deinit(idstats_t *s) {
    ca_big_free(s->tab);
    s->tab = NULL;
}

void idstats_clear(idstats_t *s) {
    memset(s->tab, 0, sizeof(idstat_t) * IDSTATS_CAP);
    s->used = 0;
    s->overflow = 0;
}

static uint32_t mkkey(const ca_frame_t *f) {
    return (((uint32_t)(f->bus & 1) << 30) | ((f->flags & CA_F_EXT) ? 1u << 29 : 0) | (f->id & 0x1FFFFFFFu)) + 1u;
}

static idstat_t *find(idstats_t *s, uint32_t key, bool create) {
    uint32_t h = key * 2654435761u;
    for (uint32_t i = 0; i < IDSTATS_CAP; i++) {
        idstat_t *e = &s->tab[(h + i) & (IDSTATS_CAP - 1)];
        if (e->key == key) return e;
        if (e->key == 0) {
            if (!create || s->used >= IDSTATS_CAP * 3 / 4) {
                if (create) s->overflow++;
                return NULL;
            }
            e->key = key;
            s->used++;
            return e;
        }
    }
    return NULL;
}

void idstats_update(idstats_t *s, const ca_frame_t *f) {
    idstat_t *e = find(s, mkkey(f), true);
    if (!e) return;
    uint8_t n = f->len;
    uint64_t mask = 0;
    for (uint8_t i = 0; i < n; i++)
        if (i >= e->len || e->data[i] != f->data[i]) mask |= 1ull << i;
    for (uint8_t i = CA_MIN(n, e->len); i < CA_MAX(n, e->len) && i < 64; i++) mask |= 1ull << i;
    e->change_mask |= mask;
    memcpy(e->data, f->data, n);
    e->len = n;
    e->flags = f->flags & (CA_F_EXT | CA_F_FDF | CA_F_BRS | CA_F_TX | CA_F_BLOCKED);
    e->count++;
    e->window_count++;
    e->last_ts = f->ts_us;
    e->dirty = true;
}

void idstats_tick(idstats_t *s, uint64_t now) {
    uint64_t dt = now - s->window_start;
    if (dt < 100000) return;
    for (uint32_t i = 0; i < IDSTATS_CAP; i++) {
        idstat_t *e = &s->tab[i];
        if (!e->key) continue;
        uint32_t r = (uint32_t)((uint64_t)e->window_count * 10000000u / dt);
        if (r != e->rate_x10) e->dirty = true;
        e->rate_x10 = r;
        e->window_count = 0;
    }
    s->window_start = now;
}

int idstats_collect(idstats_t *s, idstat_t *out, int max, bool full, uint32_t *cursor) {
    int n = 0;
    uint32_t i = cursor ? *cursor : 0;
    for (; i < IDSTATS_CAP && n < max; i++) {
        idstat_t *e = &s->tab[i];
        if (!e->key || (!full && !e->dirty)) continue;
        out[n++] = *e;
        e->dirty = false;
        e->change_mask = 0;
    }
    if (cursor) *cursor = i >= IDSTATS_CAP ? 0 : i;
    return n;
}
