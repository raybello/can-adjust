#include "ca/isotp.h"

#define TAG "isotp"

void isotp_cfg_default(isotp_cfg_t *c, uint32_t tx_id, uint32_t rx_id, bool ext) {
    memset(c, 0, sizeof *c);
    c->tx_id = tx_id;
    c->rx_id = rx_id;
    c->ext = ext;
    c->tx_dl = 8;
    c->padding = true;
    c->pad_byte = 0xCC;
    c->bs = 0;
    c->stmin = 0;
    c->n_bs_ms = 1000;
    c->n_cr_ms = 1000;
    c->wft_max = 10;
}

void isotp_init(isotp_link_t *l, const isotp_cfg_t *cfg, uint8_t *tx_buf, uint32_t tx_cap, uint8_t *rx_buf,
                uint32_t rx_cap) {
    isotp_send_fn s = l->send;
    isotp_rx_fn r = l->on_rx;
    isotp_done_fn d = l->on_tx_done, e = l->on_rx_error;
    isotp_ff_fn ff = l->on_rx_ff;
    void *ctx = l->ctx;
    memset(l, 0, sizeof *l);
    l->send = s;
    l->on_rx = r;
    l->on_tx_done = d;
    l->on_rx_error = e;
    l->on_rx_ff = ff;
    l->ctx = ctx;
    l->cfg = *cfg;
    if (l->cfg.tx_dl < 8) l->cfg.tx_dl = 8;
    if (!l->cfg.fd) l->cfg.tx_dl = 8;
    l->cfg.tx_dl = ca_fd_round_len(l->cfg.tx_dl);
    l->tx_buf = tx_buf;
    l->tx_cap = tx_cap;
    l->rx_buf = rx_buf;
    l->rx_cap = rx_cap;
}

void isotp_reset(isotp_link_t *l) {
    l->tx_state = ISOTP_IDLE;
    l->rx_state = ISOTP_RX_IDLE;
    l->tx_has_pending = false;
}

bool isotp_busy(const isotp_link_t *l) { return l->tx_state != ISOTP_IDLE; }

uint32_t isotp_stmin_to_us(uint8_t st) {
    if (st <= 0x7F) return (uint32_t)st * 1000u;
    if (st >= 0xF1 && st <= 0xF9) return (uint32_t)(st - 0xF0) * 100u;
    return 127000u;
}

static void frame_init(isotp_link_t *l, ca_frame_t *f, uint32_t id) {
    memset(f, 0, sizeof *f);
    f->id = id;
    if (l->cfg.ext) f->flags |= CA_F_EXT;
    if (l->cfg.fd) {
        f->flags |= CA_F_FDF;
        if (l->cfg.brs) f->flags |= CA_F_BRS;
    }
}

static void frame_finish(isotp_link_t *l, ca_frame_t *f, uint8_t used) {
    uint8_t len = used;
    if (l->cfg.fd) {
        len = ca_fd_round_len(used);
        if (len < 8 && l->cfg.padding) len = 8;
    } else if (l->cfg.padding) {
        len = 8;
    }
    if (len > used) memset(f->data + used, l->cfg.pad_byte, (size_t)(len - used));
    f->len = len;
}

/* Send now, or park the frame if the lower layer is busy. */
static int emit(isotp_link_t *l, const ca_frame_t *f) {
    if (l->tx_has_pending) return CA_ERR_AGAIN;
    int r = l->send(l->ctx, f);
    if (r == CA_ERR_AGAIN) {
        l->tx_pending = *f;
        l->tx_has_pending = true;
        return CA_OK;
    }
    return r;
}

static void send_fc(isotp_link_t *l, uint8_t fs) {
    if (l->cfg.listen) return;
    ca_frame_t f;
    frame_init(l, &f, l->cfg.tx_id);
    f.data[0] = (uint8_t)(0x30 | fs);
    f.data[1] = l->cfg.bs;
    f.data[2] = l->cfg.stmin;
    frame_finish(l, &f, 3);
    emit(l, &f);
}

static void tx_finish(isotp_link_t *l, int status) {
    l->tx_state = ISOTP_IDLE;
    if (l->on_tx_done) l->on_tx_done(l->ctx, l, status);
}

static void send_next_cf(isotp_link_t *l, uint64_t now) {
    ca_frame_t f;
    frame_init(l, &f, l->cfg.tx_id);
    uint32_t room = (uint32_t)l->cfg.tx_dl - 1u;
    uint32_t n = CA_MIN(room, l->tx_len - l->tx_off);
    f.data[0] = (uint8_t)(0x20 | (l->tx_sn & 0x0F));
    memcpy(f.data + 1, l->tx_buf + l->tx_off, n);
    frame_finish(l, &f, (uint8_t)(1 + n));
    if (emit(l, &f) != CA_OK) return; /* retry next poll */
    l->tx_off += n;
    l->tx_sn = (uint8_t)((l->tx_sn + 1) & 0x0F);
    if (l->tx_off >= l->tx_len) {
        tx_finish(l, ISOTP_OK);
        return;
    }
    if (l->tx_bs) {
        if (--l->tx_bs_left == 0) {
            l->tx_state = ISOTP_TX_WAIT_FC;
            l->tx_deadline_us = now + (uint64_t)l->cfg.n_bs_ms * 1000u;
            return;
        }
    }
    l->tx_next_us = now + l->tx_stmin_us;
}

int isotp_send(isotp_link_t *l, const uint8_t *data, uint32_t len, uint64_t now) {
    if (l->tx_state != ISOTP_IDLE) return ISOTP_ERR_BUSY;
    if (len > l->tx_cap || len == 0) return CA_ERR_INVALID;
    memcpy(l->tx_buf, data, len);
    l->tx_len = len;
    ca_frame_t f;
    frame_init(l, &f, l->cfg.tx_id);
    uint8_t dl = l->cfg.tx_dl;
    if (len <= 7) {
        f.data[0] = (uint8_t)len;
        memcpy(f.data + 1, data, len);
        /* A classic SF fits in 8 bytes even on FD links. */
        bool fd = l->cfg.fd;
        frame_finish(l, &f, (uint8_t)(1 + len));
        if (fd && f.len > 8) f.len = 8;
        l->tx_state = ISOTP_TX_SF;
        int r = emit(l, &f);
        if (r) {
            l->tx_state = ISOTP_IDLE;
            return r;
        }
        if (!l->tx_has_pending) tx_finish(l, ISOTP_OK);
        return CA_OK;
    }
    if (l->cfg.fd && len <= (uint32_t)dl - 2u) {
        f.data[0] = 0x00;
        f.data[1] = (uint8_t)len;
        memcpy(f.data + 2, data, len);
        frame_finish(l, &f, (uint8_t)(2 + len));
        l->tx_state = ISOTP_TX_SF;
        int r = emit(l, &f);
        if (r) {
            l->tx_state = ISOTP_IDLE;
            return r;
        }
        if (!l->tx_has_pending) tx_finish(l, ISOTP_OK);
        return CA_OK;
    }
    uint32_t hdr, n;
    if (len <= 4095) {
        f.data[0] = (uint8_t)(0x10 | ((len >> 8) & 0x0F));
        f.data[1] = (uint8_t)len;
        hdr = 2;
    } else {
        f.data[0] = 0x10;
        f.data[1] = 0x00;
        f.data[2] = (uint8_t)(len >> 24);
        f.data[3] = (uint8_t)(len >> 16);
        f.data[4] = (uint8_t)(len >> 8);
        f.data[5] = (uint8_t)len;
        hdr = 6;
    }
    n = (uint32_t)dl - hdr;
    memcpy(f.data + hdr, data, n);
    frame_finish(l, &f, (uint8_t)dl);
    int r = emit(l, &f);
    if (r) return r;
    l->tx_off = n;
    l->tx_sn = 1;
    l->tx_wft = 0;
    l->tx_state = ISOTP_TX_WAIT_FC;
    l->tx_deadline_us = now + (uint64_t)l->cfg.n_bs_ms * 1000u;
    return CA_OK;
}

static void rx_deliver(isotp_link_t *l, const uint8_t *d, uint32_t n) {
    if (l->on_rx) l->on_rx(l->ctx, l, d, n);
}

static void rx_error(isotp_link_t *l, int err) {
    l->rx_state = ISOTP_RX_IDLE;
    if (l->on_rx_error) l->on_rx_error(l->ctx, l, err);
}

bool isotp_on_frame(isotp_link_t *l, const ca_frame_t *f, uint64_t now) {
    if (f->id != l->cfg.rx_id || ((f->flags & CA_F_EXT) != 0) != l->cfg.ext || f->len < 1) return false;
    const uint8_t *d = f->data;
    uint8_t pci = d[0] >> 4;
    switch (pci) {
    case 0x0: { /* single frame */
        uint32_t n = d[0] & 0x0F, off = 1;
        if (n == 0) {
            if (f->len < 2) return true;
            n = d[1];
            off = 2;
        }
        if (n == 0 || n + off > f->len) return true;
        if (l->rx_state == ISOTP_RX_CF) rx_error(l, ISOTP_ERR_SEQ); /* new message aborts old */
        rx_deliver(l, d + off, n);
        return true;
    }
    case 0x1: { /* first frame */
        if (f->len < 2) return true; /* malformed: shorter than its own header */
        uint32_t total = ((uint32_t)(d[0] & 0x0F) << 8) | d[1], off = 2;
        if (total == 0) {
            if (f->len < 6) return true;
            total = ca_rd_u32be(d + 2);
            off = 6;
        }
        if (f->len <= off || total <= (uint32_t)(f->len - off)) return true; /* no payload / not multi-frame */
        if (l->rx_state == ISOTP_RX_CF) rx_error(l, ISOTP_ERR_SEQ);
        if (total > l->rx_cap) {
            send_fc(l, 2); /* overflow */
            if (l->on_rx_error) l->on_rx_error(l->ctx, l, ISOTP_ERR_OVERFLOW);
            return true;
        }
        uint32_t n = CA_MIN((uint32_t)f->len - off, total);
        memcpy(l->rx_buf, d + off, n);
        l->rx_len = total;
        l->rx_off = n;
        l->rx_sn = 1;
        l->rx_bs_count = 0;
        l->rx_state = ISOTP_RX_CF;
        l->rx_deadline_us = now + (uint64_t)l->cfg.n_cr_ms * 1000u;
        if (l->on_rx_ff) l->on_rx_ff(l->ctx, l, total);
        send_fc(l, 0);
        return true;
    }
    case 0x2: { /* consecutive frame */
        if (l->rx_state != ISOTP_RX_CF) return true;
        if ((d[0] & 0x0F) != (l->rx_sn & 0x0F)) {
            rx_error(l, ISOTP_ERR_SEQ);
            return true;
        }
        uint32_t n = CA_MIN((uint32_t)f->len - 1u, l->rx_len - l->rx_off);
        memcpy(l->rx_buf + l->rx_off, d + 1, n);
        l->rx_off += n;
        l->rx_sn = (uint8_t)((l->rx_sn + 1) & 0x0F);
        l->rx_deadline_us = now + (uint64_t)l->cfg.n_cr_ms * 1000u;
        if (l->rx_off >= l->rx_len) {
            l->rx_state = ISOTP_RX_IDLE;
            rx_deliver(l, l->rx_buf, l->rx_len);
        } else if (l->cfg.bs && ++l->rx_bs_count >= l->cfg.bs) {
            l->rx_bs_count = 0;
            send_fc(l, 0);
        }
        return true;
    }
    case 0x3: { /* flow control (for our transmission) */
        if (l->tx_state != ISOTP_TX_WAIT_FC) return true;
        uint8_t fs = d[0] & 0x0F;
        if (fs == 0) {
            l->tx_bs = f->len > 1 ? d[1] : 0;
            l->tx_bs_left = l->tx_bs;
            l->tx_stmin_us = isotp_stmin_to_us(f->len > 2 ? d[2] : 0);
            l->tx_state = ISOTP_TX_CF;
            l->tx_next_us = now;
            send_next_cf(l, now);
        } else if (fs == 1) {
            if (++l->tx_wft > l->cfg.wft_max) tx_finish(l, ISOTP_ERR_WFT);
            else l->tx_deadline_us = now + (uint64_t)l->cfg.n_bs_ms * 1000u;
        } else {
            tx_finish(l, ISOTP_ERR_OVERFLOW);
        }
        return true;
    }
    default: return true;
    }
}

uint64_t isotp_poll(isotp_link_t *l, uint64_t now) {
    uint64_t next = UINT64_MAX;
    if (l->tx_has_pending) {
        int r = l->send(l->ctx, &l->tx_pending);
        if (r != CA_ERR_AGAIN) {
            l->tx_has_pending = false;
            if (l->tx_state == ISOTP_TX_SF) tx_finish(l, r == CA_OK ? ISOTP_OK : r);
        } else {
            next = now + 100;
        }
    }
    if (l->tx_state == ISOTP_TX_WAIT_FC) {
        if (now >= l->tx_deadline_us) tx_finish(l, ISOTP_ERR_TIMEOUT_BS);
        else next = CA_MIN(next, l->tx_deadline_us);
    } else if (l->tx_state == ISOTP_TX_CF && !l->tx_has_pending) {
        while (l->tx_state == ISOTP_TX_CF && now >= l->tx_next_us && !l->tx_has_pending) {
            send_next_cf(l, now);
            if (l->tx_stmin_us) break;
        }
        if (l->tx_state == ISOTP_TX_CF) next = CA_MIN(next, l->tx_next_us);
        if (l->tx_state == ISOTP_TX_WAIT_FC) next = CA_MIN(next, l->tx_deadline_us);
    }
    if (l->rx_state == ISOTP_RX_CF) {
        if (now >= l->rx_deadline_us) rx_error(l, ISOTP_ERR_TIMEOUT_CR);
        else next = CA_MIN(next, l->rx_deadline_us);
    }
    return next;
}
