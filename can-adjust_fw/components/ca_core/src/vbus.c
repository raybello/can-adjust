#include "ca/vbus.h"

void vbus_init(vbus_t *b) {
    memset(b, 0, sizeof *b);
    b->rng = 0x12345678u;
}

void vbus_attach(vbus_t *b, vbus_node_t *n) {
    n->next = b->nodes;
    b->nodes = n;
}

void vbus_detach(vbus_t *b, vbus_node_t *n) {
    for (vbus_node_t **p = &b->nodes; *p; p = &(*p)->next) {
        if (*p == n) {
            *p = n->next;
            n->next = NULL;
            return;
        }
    }
}

/* Lower value wins arbitration. Base id compared first; std beats ext on ties. */
static uint64_t prio(const ca_frame_t *f) {
    if (f->flags & CA_F_EXT) return ((uint64_t)(f->id >> 18) << 20) | (1u << 19) | (f->id & 0x3FFFFu);
    return ((uint64_t)f->id << 20);
}

static bool rate_ok(const vbus_node_t *rx, const vbus_t *b, const ca_frame_t *f) {
    if (rx->nominal_bps != b->tx_nominal) return false;
    if (f->flags & CA_F_FDF) {
        if (!rx->fd_capable) return false;
        if ((f->flags & CA_F_BRS) && rx->data_bps != b->tx_data) return false;
    }
    return true;
}

static uint32_t rnd(vbus_t *b) {
    b->rng ^= b->rng << 13;
    b->rng ^= b->rng >> 17;
    b->rng ^= b->rng << 5;
    return b->rng;
}

static void complete(vbus_t *b) {
    const ca_frame_t *f = &b->in_flight;
    uint64_t t = b->busy_until;
    bool corrupt = b->fault_error_permille && (rnd(b) % 1000u) < b->fault_error_permille;
    bool acked = false;
    for (vbus_node_t *n = b->nodes; n; n = n->next) {
        if (n == b->tx_node || !n->online) continue;
        if (!corrupt && rate_ok(n, b, f)) {
            if (n->ops->rx) n->ops->rx(n, f, t);
            if (!n->listen_only) acked = true;
        } else if (n->ops->rx_error) {
            n->ops->rx_error(n, t);
        }
    }
    if (b->tx_node && b->tx_node->peers_ack) acked = true;
    if (b->fault_no_ack) acked = false;
    if (corrupt) {
        b->errors++;
        acked = false;
    }
    if (!acked) b->no_acks++;
    else b->frames++;
    vbus_node_t *tx = b->tx_node;
    b->busy = false;
    b->tx_node = NULL;
    b->idle_since = t;
    if (tx && tx->ops->tx_done)
        tx->ops->tx_done(tx, f, t, corrupt ? VBUS_TX_ERROR : acked ? VBUS_TX_OK : VBUS_TX_NO_ACK);
}

void vbus_advance(vbus_t *b, uint64_t now) {
    for (int guard = 0; guard < 10000; guard++) {
        if (b->busy) {
            if (b->busy_until > now) return;
            complete(b);
            continue;
        }
        /* arbitration among ready frames */
        vbus_node_t *win = NULL;
        ca_frame_t best, cand;
        uint64_t start = UINT64_MAX;
        for (vbus_node_t *n = b->nodes; n; n = n->next) {
            if (!n->online || n->listen_only || !n->ops->peek_tx) continue;
            if (!n->ops->peek_tx(n, &cand)) continue;
            uint64_t ready = CA_MAX(cand.ts_us, b->idle_since);
            if (ready > now) continue;
            /* frames ready earliest start first; same start -> arbitration */
            if (!win || ready < start || (ready == start && prio(&cand) < prio(&best))) {
                win = n;
                best = cand;
                start = ready;
            }
        }
        if (!win) return;
        b->busy = true;
        b->tx_node = win;
        b->in_flight = best;
        b->tx_nominal = win->nominal_bps;
        b->tx_data = win->data_bps;
        uint32_t dur = ca_frame_duration_us(&best, win->nominal_bps, win->data_bps);
        if (dur == 0) dur = 1;
        b->busy_until = start + dur;
        b->busy_us_total += dur;
    }
}
