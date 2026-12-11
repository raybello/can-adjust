/*
 * MCP2518FD register-level emulator. See mcp2518fd_emu.h.
 * Behaviour follows the MCP2518FD datasheet (DS20006027) register
 * descriptions; deviations are listed in docs/EMULATOR.md.
 */
#include "ca/mcp2518fd_emu.h"

#define TAG "mcpemu"

/* ------------------------------------------------------------ helpers */
static uint32_t g32(const uint8_t *p) { return ca_rd_u32le(p); }
static void s32(uint8_t *p, uint32_t v) { ca_wr_u32le(p, v); }
static uint32_t creg(const mcp_emu_t *e, uint16_t a) { return g32(&e->ctrl[a]); }
static void creg_set(mcp_emu_t *e, uint16_t a, uint32_t v) { s32(&e->ctrl[a], v); }
static uint32_t sreg(const mcp_emu_t *e, uint16_t a) { return g32(&e->sfr[a - MCP_SFR_START]); }
static void sreg_set(mcp_emu_t *e, uint16_t a, uint32_t v) { s32(&e->sfr[a - MCP_SFR_START], v); }

uint8_t mcp_emu_opmode(const mcp_emu_t *e) { return (uint8_t)((creg(e, MCP_C1CON) >> MCP_CON_OPMOD_SHIFT) & 7); }
static bool in_config(const mcp_emu_t *e) { return mcp_emu_opmode(e) == MCP_MODE_CONFIG; }

static uint32_t fifocon(const mcp_emu_t *e, int n) { return creg(e, (uint16_t)MCP_C1FIFOCON(n)); }

static void reset_regs(mcp_emu_t *e) {
    memset(e->ctrl, 0, sizeof e->ctrl);
    memset(e->sfr, 0, sizeof e->sfr);
    memset(e->fifo, 0, sizeof e->fifo);
    memset(&e->tef, 0, sizeof e->tef);
    creg_set(e, MCP_C1CON, MCP_CON_RESET);
    creg_set(e, MCP_C1NBTCFG, 0x003E0F0Fu);
    creg_set(e, MCP_C1DBTCFG, 0x000E0303u);
    creg_set(e, MCP_C1TDC, 0x00021000u);
    creg_set(e, MCP_C1VEC, 0x40400040u);
    creg_set(e, MCP_C1TEFCON, 0x00000400u);
    creg_set(e, MCP_C1TXQCON, 0x00600480u); /* TXEN reads 1 for TXQ, TXAT=3 */
    for (int n = 1; n < MCP_EMU_FIFOS; n++) creg_set(e, (uint16_t)MCP_C1FIFOCON(n), 0x00600400u);
    sreg_set(e, MCP_OSC, 0x00000460u);
    sreg_set(e, MCP_IOCON, 0x03000003u);
    sreg_set(e, MCP_DEVID, 0x00000010u); /* ID=1 (MCP2518FD), REV=0 */
    memset(e->ram_init_mask, 0, sizeof e->ram_init_mask);
    e->osc_delay_rem = e->errata_osc_delay_reads;
    if (e->osc_delay_rem > 0) {
        sreg_set(e, MCP_OSC, sreg(e, MCP_OSC) & ~(MCP_OSC_OSCRDY | MCP_OSC_SCLKRDY));
    }
    e->tec = e->rec = 0;
    e->busoff = false;
    e->ram_overflow = false;
    e->ram_used = 0;
    e->tbc_frozen = 0;
    e->tbc_origin = e->now;
    e->node.online = false;
}

/* ------------------------------------------------------------ timing */
static uint32_t tbc_now(const mcp_emu_t *e) {
    uint32_t tscon = creg(e, MCP_C1TSCON);
    if (!(tscon & MCP_TSCON_TBCEN)) return e->tbc_frozen;
    uint32_t pre = (tscon & 0x3FF) + 1u;
    uint64_t ticks = (e->now - e->tbc_origin) * (uint64_t)e->sysclk / pre / 1000000u;
    return e->tbc_frozen + (uint32_t)ticks;
}

static uint32_t rate_from(uint32_t sysclk, uint32_t brp, uint32_t ts1, uint32_t ts2) {
    uint32_t tq = (brp + 1) * (1 + ts1 + 1 + ts2 + 1);
    return tq ? sysclk / tq : 0;
}

static void update_node(mcp_emu_t *e) {
    uint8_t m = mcp_emu_opmode(e);
    uint32_t nb = creg(e, MCP_C1NBTCFG), db = creg(e, MCP_C1DBTCFG);
    e->node.nominal_bps = rate_from(e->sysclk, nb >> 24, (nb >> 16) & 0xFF, (nb >> 8) & 0x7F);
    e->node.data_bps = rate_from(e->sysclk, db >> 24, (db >> 16) & 0x1F, (db >> 8) & 0xF);
    e->node.fd_capable = m != MCP_MODE_NORMAL_20;
    e->node.listen_only = m == MCP_MODE_LISTEN_ONLY;
    e->node.online = !e->busoff && (m == MCP_MODE_NORMAL_FD || m == MCP_MODE_NORMAL_20 || m == MCP_MODE_LISTEN_ONLY ||
                                    m == MCP_MODE_EXT_LOOPBACK || m == MCP_MODE_RESTRICTED);
}

/* ------------------------------------------------------------ allocation */
static bool allocate(mcp_emu_t *e) {
    uint32_t con = creg(e, MCP_C1CON);
    uint32_t off = 0;
    memset(&e->tef, 0, sizeof e->tef);
    if (con & MCP_CON_STEF) {
        uint32_t tc = creg(e, MCP_C1TEFCON);
        e->tef.base = (uint16_t)off;
        e->tef.depth = (uint8_t)(((tc >> MCP_FIFO_FSIZE_SHIFT) & 0x1F) + 1);
        e->tef.obj_size = (uint8_t)(8 + ((tc & MCP_FIFO_RXTSEN) ? 4 : 0));
        off += (uint32_t)e->tef.depth * e->tef.obj_size;
    }
    for (int n = 0; n < MCP_EMU_FIFOS; n++) {
        mcp_emu_fifo_t *f = &e->fifo[n];
        memset(f, 0, sizeof *f);
        if (n == 0 && !(con & MCP_CON_TXQEN)) continue;
        uint32_t c = fifocon(e, n);
        f->tx = n == 0 || (c & MCP_FIFO_TXEN);
        f->depth = (uint8_t)(((c >> MCP_FIFO_FSIZE_SHIFT) & 0x1F) + 1);
        uint32_t pl = mcp_plsize_bytes((c >> MCP_FIFO_PLSIZE_SHIFT) & 7);
        f->obj_size = (uint8_t)(8 + pl + ((!f->tx && (c & MCP_FIFO_RXTSEN)) ? 4 : 0));
        f->base = (uint16_t)off;
        off += (uint32_t)f->depth * f->obj_size;
    }
    e->ram_used = off;
    e->ram_overflow = off > MCP_RAM_SIZE;
    return !e->ram_overflow;
}

/* ------------------------------------------------------------ status */
static bool fifo_rx_flagged(const mcp_emu_t *e, int n) {
    const mcp_emu_fifo_t *f = &e->fifo[n];
    uint32_t c = fifocon(e, n);
    bool ne = f->count > 0, half = f->count >= (f->depth + 1) / 2, full = f->count == f->depth;
    return (ne && (c & MCP_FIFO_TFNRFNIE)) || (half && (c & MCP_FIFO_TFHRFHIE)) || (full && (c & MCP_FIFO_TFERFFIE));
}

static bool fifo_tx_flagged(const mcp_emu_t *e, int n) {
    const mcp_emu_fifo_t *f = &e->fifo[n];
    uint32_t c = fifocon(e, n);
    bool nf = f->count < f->depth, half = f->count <= f->depth / 2, empty = f->count == 0;
    return (nf && (c & MCP_FIFO_TFNRFNIE)) || (half && (c & MCP_FIFO_TFHRFHIE)) || (empty && (c & MCP_FIFO_TFERFFIE));
}

static void refresh(mcp_emu_t *e) {
    bool cfg = in_config(e);
    uint32_t rxif = 0, txif = 0, rxovif = 0, txatif = 0, txreq = 0;
    for (int n = 0; n < MCP_EMU_FIFOS; n++) {
        mcp_emu_fifo_t *f = &e->fifo[n];
        uint16_t sa = (uint16_t)MCP_C1FIFOSTA(n), ua = (uint16_t)MCP_C1FIFOUA(n), ca = (uint16_t)MCP_C1FIFOCON(n);
        uint32_t sta = creg(e, sa) & (MCP_STA_RXOVIF | MCP_STA_TXATIF | MCP_STA_TXERR | MCP_STA_TXLARB | MCP_STA_TXABT);
        uint32_t con = creg(e, ca) & ~(MCP_FIFO_UINC | MCP_FIFO_TXREQ | MCP_FIFO_FRESET);
        if (cfg || f->depth == 0) {
            creg_set(e, sa, sta);
            creg_set(e, ua, 0);
            creg_set(e, ca, con);
            continue;
        }
        uint32_t idx;
        if (f->tx) {
            if (f->count < f->depth) sta |= MCP_STA_TFNRFNIF;
            if (f->count <= f->depth / 2) sta |= MCP_STA_TFHRFHIF;
            if (f->count == 0) sta |= MCP_STA_TFERFFIF;
            idx = f->head;
            if (f->txreq) {
                con |= MCP_FIFO_TXREQ;
                txreq |= 1u << n;
            }
            if (fifo_tx_flagged(e, n)) txif |= 1u << n;
        } else {
            if (f->count > 0) sta |= MCP_STA_TFNRFNIF;
            if (f->count >= (f->depth + 1) / 2) sta |= MCP_STA_TFHRFHIF;
            if (f->count == f->depth) sta |= MCP_STA_TFERFFIF;
            idx = f->tail;
            if (fifo_rx_flagged(e, n)) rxif |= 1u << n;
        }
        if (sta & MCP_STA_RXOVIF) rxovif |= 1u << n;
        if (sta & MCP_STA_TXATIF) txatif |= 1u << n;
        sta |= (idx & 0x1F) << MCP_STA_FIFOCI_SHIFT;
        creg_set(e, sa, sta);
        creg_set(e, ua, (uint32_t)(f->base + idx * f->obj_size));
        creg_set(e, ca, con);
    }
    creg_set(e, MCP_C1RXIF, rxif);
    creg_set(e, MCP_C1TXIF, txif);
    creg_set(e, MCP_C1RXOVIF, rxovif);
    creg_set(e, MCP_C1TXATIF, txatif);
    creg_set(e, MCP_C1TXREQ, txreq);
    /* TEF */
    uint32_t tsta = creg(e, MCP_C1TEFSTA) & MCP_STA_RXOVIF;
    uint32_t tcon = creg(e, MCP_C1TEFCON);
    bool tefif = false;
    if (!cfg && e->tef.depth) {
        if (e->tef.count > 0) tsta |= MCP_STA_TFNRFNIF;
        if (e->tef.count >= (e->tef.depth + 1) / 2) tsta |= MCP_STA_TFHRFHIF;
        if (e->tef.count == e->tef.depth) tsta |= MCP_STA_TFERFFIF;
        creg_set(e, MCP_C1TEFUA, (uint32_t)(e->tef.base + e->tef.tail * e->tef.obj_size));
        tefif = ((tsta & MCP_STA_TFNRFNIF) && (tcon & MCP_FIFO_TFNRFNIE)) ||
                ((tsta & MCP_STA_TFHRFHIF) && (tcon & MCP_FIFO_TFHRFHIE)) ||
                ((tsta & MCP_STA_TFERFFIF) && (tcon & MCP_FIFO_TFERFFIE)) || ((tsta & MCP_STA_RXOVIF) && (tcon & MCP_FIFO_RXOVIE));
    } else {
        creg_set(e, MCP_C1TEFUA, 0);
    }
    creg_set(e, MCP_C1TEFSTA, tsta);
    creg_set(e, MCP_C1TEFCON, tcon & ~(MCP_FIFO_UINC | MCP_FIFO_FRESET));
    /* C1INT summary flags */
    uint32_t in = creg(e, MCP_C1INT);
    in &= ~(MCP_INT_TXIF | MCP_INT_RXIF | MCP_INT_TEFIF | MCP_INT_RXOVIF | MCP_INT_TXATIF | MCP_INT_ECCIF |
            MCP_INT_SPICRCIF);
    if (txif) in |= MCP_INT_TXIF;
    if (rxif) in |= MCP_INT_RXIF;
    if (tefif) in |= MCP_INT_TEFIF;
    if (rxovif) in |= MCP_INT_RXOVIF;
    if (txatif) in |= MCP_INT_TXATIF;
    if (sreg(e, MCP_ECCSTAT) & (MCP_ECCSTAT_SECIF | MCP_ECCSTAT_DEDIF)) in |= MCP_INT_ECCIF;
    if (sreg(e, MCP_CRC) & (MCP_CRC_CRCERRIF | MCP_CRC_FERRIF)) in |= MCP_INT_SPICRCIF;
    creg_set(e, MCP_C1INT, in);
    /* error counters */
    uint32_t trec = (uint32_t)CA_MIN(e->rec, 255) | ((uint32_t)CA_MIN(e->tec, 255) << 8);
    if (e->tec >= 96 || e->rec >= 96) trec |= MCP_TREC_EWARN;
    if (e->rec >= 96) trec |= MCP_TREC_RXWARN;
    if (e->tec >= 96) trec |= MCP_TREC_TXWARN;
    if (e->rec >= 128) trec |= MCP_TREC_RXBP;
    if (e->tec >= 128) trec |= MCP_TREC_TXBP;
    if (e->busoff) trec |= MCP_TREC_TXBO;
    creg_set(e, MCP_C1TREC, trec);
    creg_set(e, MCP_C1TBC, tbc_now(e));
    /* TDC: report a plausible measured TDCV when auto */
    uint32_t tdc = creg(e, MCP_C1TDC) & ~0x3Fu;
    if (((tdc >> MCP_TDC_MODE_SHIFT) & 3) == MCP_TDC_MODE_AUTO) tdc |= 12;
    creg_set(e, MCP_C1TDC, tdc);
}

static void update_pins(mcp_emu_t *e) {
    uint32_t in = creg(e, MCP_C1INT), io = sreg(e, MCP_IOCON);
    bool p0 = !(io & MCP_IOCON_PM0) && (in & MCP_INT_TXIF) && (in & (MCP_INT_TXIF << MCP_INT_IE_SHIFT));
    bool p1 = !(io & MCP_IOCON_PM1) && (in & MCP_INT_RXIF) && (in & (MCP_INT_RXIF << MCP_INT_IE_SHIFT));
    bool lv[2] = {p0, p1};
    for (int i = 0; i < 2; i++) {
        if (lv[i] != e->pin_state[i]) {
            e->pin_state[i] = lv[i];
            if (e->pin_cb) e->pin_cb(e->pin_ctx, i, lv[i]);
        }
    }
}

static void sync(mcp_emu_t *e) {
    refresh(e);
    update_pins(e);
}

bool mcp_emu_pin(const mcp_emu_t *e, int pin) { return e->pin_state[pin & 1]; }

/* ------------------------------------------------------------ mode */
static void set_opmode(mcp_emu_t *e, uint8_t m) {
    uint32_t con = creg(e, MCP_C1CON);
    con = (con & ~(7u << MCP_CON_OPMOD_SHIFT)) | ((uint32_t)m << MCP_CON_OPMOD_SHIFT);
    creg_set(e, MCP_C1CON, con);
    uint32_t in = creg(e, MCP_C1INT) | MCP_INT_MODIF;
    creg_set(e, MCP_C1INT, in);
    update_node(e);
}

static void request_mode(mcp_emu_t *e, uint8_t req) {
    uint8_t cur = mcp_emu_opmode(e);
    if (req == cur) return;
    if (req == MCP_MODE_CONFIG) {
        /* pending transmissions are aborted when entering configuration */
        for (int n = 0; n < MCP_EMU_FIFOS; n++) e->fifo[n].txreq = false;
        set_opmode(e, req);
        return;
    }
    if (cur == MCP_MODE_CONFIG) {
        if (!allocate(e)) {
            uint32_t in = creg(e, MCP_C1INT) | MCP_INT_SERRIF;
            creg_set(e, MCP_C1INT, in);
            CA_LOGW(TAG, "%s: RAM overflow, staying in config", e->node.name);
            return;
        }
    } else if (req != MCP_MODE_SLEEP && cur != MCP_MODE_SLEEP && req != cur) {
        /* datasheet: switching between operating modes must go through configuration
         * except Normal <-> Sleep/Listen-only/Restricted. Allow those, reject others. */
        bool ok = (req == MCP_MODE_LISTEN_ONLY || req == MCP_MODE_RESTRICTED || cur == MCP_MODE_LISTEN_ONLY ||
                   cur == MCP_MODE_RESTRICTED);
        if (!ok) return;
    }
    set_opmode(e, req);
}

/* ------------------------------------------------------------ RAM objects */
static uint8_t *ram_at(mcp_emu_t *e, uint32_t off) { return off < MCP_RAM_SIZE ? &e->ram[off] : NULL; }

static bool write_rx(mcp_emu_t *e, int n, const ca_frame_t *fr, int filt, uint64_t t) {
    mcp_emu_fifo_t *f = &e->fifo[n];
    if (f->tx || f->depth == 0) return false;
    uint16_t sa = (uint16_t)MCP_C1FIFOSTA(n);
    if (f->count >= f->depth) {
        creg_set(e, sa, creg(e, sa) | MCP_STA_RXOVIF);
        e->rx_dropped++;
        return false;
    }
    uint32_t c = fifocon(e, n);
    uint32_t pl = mcp_plsize_bytes((c >> MCP_FIFO_PLSIZE_SHIFT) & 7);
    uint8_t *p = ram_at(e, (uint32_t)f->base + (uint32_t)f->head * f->obj_size);
    if (!p || (uint32_t)f->base + (uint32_t)(f->head + 1) * f->obj_size > MCP_RAM_SIZE) return false;
    bool ext = fr->flags & CA_F_EXT;
    uint32_t w0 = ext ? (((fr->id >> 18) & 0x7FF) | ((fr->id & 0x3FFFF) << 11)) : (fr->id & 0x7FF);
    uint8_t len = fr->len;
    if (len > pl) {
        len = (uint8_t)pl;
        creg_set(e, MCP_C1INT, creg(e, MCP_C1INT) | MCP_INT_IVMIF);
    }
    uint32_t w1 = ca_len_to_dlc(fr->len) | ((uint32_t)filt << MCP_OBJ_RX_FILHIT_SHIFT);
    if (ext) w1 |= MCP_OBJ_FLG_IDE;
    if (fr->flags & CA_F_RTR) w1 |= MCP_OBJ_FLG_RTR;
    if (fr->flags & CA_F_FDF) w1 |= MCP_OBJ_FLG_FDF;
    if (fr->flags & CA_F_BRS) w1 |= MCP_OBJ_FLG_BRS;
    if (fr->flags & CA_F_ESI) w1 |= MCP_OBJ_FLG_ESI;
    s32(p, w0);
    s32(p + 4, w1);
    uint32_t o = 8;
    if (c & MCP_FIFO_RXTSEN) {
        uint64_t save = e->now;
        e->now = t;
        s32(p + 8, tbc_now(e));
        e->now = save;
        o = 12;
    }
    memset(p + o, 0, pl);
    memcpy(p + o, fr->data, len);
    f->head = (uint8_t)((f->head + 1) % f->depth);
    f->count++;
    return true;
}

static bool filter_match(const mcp_emu_t *e, int k, const ca_frame_t *fr) {
    uint32_t obj = creg(e, (uint16_t)MCP_C1FLTOBJ(k)), msk = creg(e, (uint16_t)MCP_C1MASK(k));
    bool ext = fr->flags & CA_F_EXT;
    if (msk & MCP_MASK_MIDE) {
        if (((obj & MCP_FLTOBJ_EXIDE) != 0) != ext) return false;
    }
    uint32_t sid = ext ? (fr->id >> 18) & 0x7FF : fr->id & 0x7FF;
    if ((sid ^ obj) & msk & 0x7FF) return false;
    if (ext) {
        uint32_t eid = fr->id & 0x3FFFF;
        if ((eid ^ (obj >> 11)) & (msk >> 11) & 0x3FFFF) return false;
    }
    return true;
}

static void deliver(mcp_emu_t *e, const ca_frame_t *fr, uint64_t t) {
    for (int k = 0; k < 32; k++) {
        uint8_t fc = e->ctrl[MCP_C1FLTCON(0) + k];
        if (!(fc & MCP_FLT_EN)) continue;
        if (!filter_match(e, k, fr)) continue;
        write_rx(e, fc & 0x1F, fr, k, t);
        return;
    }
}

static int pick_tx(mcp_emu_t *e) {
    if (e->fifo[0].depth && e->fifo[0].txreq && e->fifo[0].count) return 0;
    int best = -1;
    uint32_t bp = 0;
    for (int n = 1; n < MCP_EMU_FIFOS; n++) {
        mcp_emu_fifo_t *f = &e->fifo[n];
        if (!f->tx || !f->txreq || !f->count) continue;
        uint32_t pri = (fifocon(e, n) >> MCP_FIFO_TXPRI_SHIFT) & 0x1F;
        if (best < 0 || pri > bp) {
            best = n;
            bp = pri;
        }
    }
    return best;
}

static bool read_tx_obj(mcp_emu_t *e, int n, ca_frame_t *fr, uint32_t *w1out) {
    mcp_emu_fifo_t *f = &e->fifo[n];
    uint8_t *p = ram_at(e, (uint32_t)f->base + (uint32_t)f->tail * f->obj_size);
    if (!p) return false;
    uint32_t w0 = g32(p), w1 = g32(p + 4);
    memset(fr, 0, sizeof *fr);
    bool ext = w1 & MCP_OBJ_FLG_IDE;
    fr->id = ext ? (((w0 & 0x7FF) << 18) | ((w0 >> 11) & 0x3FFFF)) : (w0 & 0x7FF);
    if (ext) fr->flags |= CA_F_EXT;
    if (w1 & MCP_OBJ_FLG_RTR) fr->flags |= CA_F_RTR;
    if (w1 & MCP_OBJ_FLG_FDF) fr->flags |= CA_F_FDF;
    if ((w1 & MCP_OBJ_FLG_BRS) && (w1 & MCP_OBJ_FLG_FDF) && !(creg(e, MCP_C1CON) & MCP_CON_BRSDIS)) fr->flags |= CA_F_BRS;
    fr->len = ca_dlc_to_len(w1 & 0xF);
    if (!(fr->flags & CA_F_FDF) && fr->len > 8) fr->len = 8;
    uint32_t pl = (uint32_t)f->obj_size - 8u;
    if (fr->len > pl) fr->len = (uint8_t)pl;
    memcpy(fr->data, p + 8, fr->len);
    fr->ts_us = f->txreq_time;
    if (w1out) *w1out = w1;
    return true;
}

static void tx_complete(mcp_emu_t *e, int n, uint64_t t) {
    mcp_emu_fifo_t *f = &e->fifo[n];
    uint8_t *p = ram_at(e, (uint32_t)f->base + (uint32_t)f->tail * f->obj_size);
    uint32_t w0 = g32(p), w1 = g32(p + 4);
    f->tail = (uint8_t)((f->tail + 1) % f->depth);
    f->count--;
    if (!f->count) f->txreq = false;
    if (e->tec) e->tec--;
    if (creg(e, MCP_C1CON) & MCP_CON_STEF && e->tef.depth) {
        if (e->tef.count >= e->tef.depth) {
            creg_set(e, MCP_C1TEFSTA, creg(e, MCP_C1TEFSTA) | MCP_STA_RXOVIF);
        } else {
            uint8_t *q = ram_at(e, (uint32_t)e->tef.base + (uint32_t)e->tef.head * e->tef.obj_size);
            s32(q, w0);
            s32(q + 4, w1);
            if (e->tef.obj_size >= 12) {
                uint64_t save = e->now;
                e->now = t;
                s32(q + 8, tbc_now(e));
                e->now = save;
            }
            e->tef.head = (uint8_t)((e->tef.head + 1) % e->tef.depth);
            e->tef.count++;
        }
    }
}

/* ------------------------------------------------------------ vbus node */

static bool node_peek(vbus_node_t *nd, ca_frame_t *out) {
    mcp_emu_t *e = nd->ctx;
    uint8_t m = mcp_emu_opmode(e);
    if (e->busoff || !(m == MCP_MODE_NORMAL_FD || m == MCP_MODE_NORMAL_20 || m == MCP_MODE_EXT_LOOPBACK)) return false;
    int n = pick_tx(e);
    if (n < 0) return false;
    if (!read_tx_obj(e, n, out, NULL)) return false;
    if ((out->flags & CA_F_FDF) && m == MCP_MODE_NORMAL_20) {
        /* FD frame in 2.0 mode: invalid message, drop */
        tx_complete(e, n, e->now);
        creg_set(e, MCP_C1INT, creg(e, MCP_C1INT) | MCP_INT_IVMIF);
        return false;
    }
    return true;
}

static void node_tx_done(vbus_node_t *nd, const ca_frame_t *fr, uint64_t t, int result) {
    bool acked = result == VBUS_TX_OK;
    mcp_emu_t *e = nd->ctx;
    e->now = CA_MAX(e->now, t);
    int n = pick_tx(e);
    if (n < 0) return;
    bool ext_lb = mcp_emu_opmode(e) == MCP_MODE_EXT_LOOPBACK;
    if (acked || ext_lb) {
        tx_complete(e, n, t);
        if (ext_lb) deliver(e, fr, t);
    } else {
        /* ISO 11898-1: an error-passive transmitter that only sees ACK errors
         * does not increment TEC (a lone node never goes bus-off). */
        if (!(result == VBUS_TX_NO_ACK && e->tec >= 128)) e->tec += 8;
        uint32_t con = creg(e, MCP_C1CON);
        uint32_t txat = (fifocon(e, n) >> MCP_FIFO_TXAT_SHIFT) & 3;
        if ((con & MCP_CON_RTXAT) && txat == 0) {
            uint16_t sa = (uint16_t)MCP_C1FIFOSTA(n);
            creg_set(e, sa, creg(e, sa) | MCP_STA_TXATIF | MCP_STA_TXERR);
            /* one-shot: discard */
            mcp_emu_fifo_t *f = &e->fifo[n];
            f->tail = (uint8_t)((f->tail + 1) % f->depth);
            f->count--;
            if (!f->count) f->txreq = false;
        }
        creg_set(e, MCP_C1INT, creg(e, MCP_C1INT) | MCP_INT_CERRIF);
        if (e->tec > 255) {
            e->busoff = true;
            uint32_t nb = e->node.nominal_bps ? e->node.nominal_bps : 500000;
            e->busoff_until = t + (uint64_t)128 * 11 * 1000000u / nb;
            update_node(e);
        }
    }
    sync(e);
}

static void node_rx(vbus_node_t *nd, const ca_frame_t *fr, uint64_t t) {
    mcp_emu_t *e = nd->ctx;
    uint8_t m = mcp_emu_opmode(e);
    if (m == MCP_MODE_CONFIG || m == MCP_MODE_SLEEP || m == MCP_MODE_INT_LOOPBACK) return;
    if (e->rec) e->rec--;
    deliver(e, fr, t);
    sync(e);
}

static void node_rx_error(vbus_node_t *nd, uint64_t t) {
    (void)t;
    mcp_emu_t *e = nd->ctx;
    if (e->rec < 255) e->rec++;
    creg_set(e, MCP_C1INT, creg(e, MCP_C1INT) | MCP_INT_CERRIF);
    uint32_t b1 = creg(e, MCP_C1BDIAG1) | (1u << 3); /* NFORMERR: nominal form error */
    creg_set(e, MCP_C1BDIAG1, b1);
    sync(e);
}

static const vbus_node_ops_t k_ops = {node_peek, node_tx_done, node_rx, node_rx_error};

/* ------------------------------------------------------------ public */
void mcp_emu_init(mcp_emu_t *e, vbus_t *bus, const char *name, uint32_t sysclk) {
    memset(e, 0, sizeof *e);
    e->sysclk = sysclk ? sysclk : 40000000u;
    e->bus = bus;
    e->node.name = name;
    e->node.ops = &k_ops;
    e->node.ctx = e;
    reset_regs(e);
    update_node(e);
    if (bus) vbus_attach(bus, &e->node);
}

void mcp_emu_set_pin_cb(mcp_emu_t *e, mcp_emu_pin_fn fn, void *ctx) {
    e->pin_cb = fn;
    e->pin_ctx = ctx;
}

void mcp_emu_set_time(mcp_emu_t *e, uint64_t now) {
    if (now > e->now) e->now = now;
}

void mcp_emu_service(mcp_emu_t *e) {
    bool changed = false;
    if (e->busoff && e->now >= e->busoff_until) {
        e->busoff = false;
        e->tec = e->rec = 0;
        update_node(e);
        changed = true;
    }
    if (mcp_emu_opmode(e) == MCP_MODE_INT_LOOPBACK) {
        int n;
        ca_frame_t fr;
        while ((n = pick_tx(e)) >= 0) {
            if (!read_tx_obj(e, n, &fr, NULL)) break;
            tx_complete(e, n, e->now);
            deliver(e, &fr, e->now);
            changed = true;
        }
    }
    /* rx/tx callbacks and SPI accesses already refresh; only re-sync when service changed state */
    if (changed) sync(e);
}

/* ---- register writes ---- */
static void write_ctrl_byte(mcp_emu_t *e, uint16_t a, uint8_t v) {
    uint16_t r = a & ~3u;
    unsigned b = a & 3u;
    bool cfg = in_config(e);
    uint8_t *p = &e->ctrl[a];

    if (r == MCP_C1CON) {
        if (b == 3) {
            if (v & 0x08) { /* ABAT */
                for (int n = 0; n < MCP_EMU_FIFOS; n++) {
                    if (e->fifo[n].txreq) {
                        e->fifo[n].txreq = false;
                        e->fifo[n].count = 0;
                        e->fifo[n].head = e->fifo[n].tail = 0;
                        uint16_t sa = (uint16_t)MCP_C1FIFOSTA(n);
                        creg_set(e, sa, creg(e, sa) | MCP_STA_TXABT);
                    }
                }
            }
            *p = (uint8_t)((cfg ? (v & 0xF0) : (*p & 0xF0)) | (v & 0x07));
            request_mode(e, v & 7);
        } else if (b == 2) {
            if (cfg) *p = (uint8_t)((*p & 0xE0) | (v & 0x1F));
        } else if (cfg) {
            *p = b == 1 ? (uint8_t)((*p & 0x08) | (v & ~0x08)) : v;
        }
        return;
    }
    if (r == MCP_C1NBTCFG || r == MCP_C1DBTCFG || r == MCP_C1TDC) {
        if (cfg) {
            if (r == MCP_C1TDC && b == 0) *p = (uint8_t)(*p & 0x3F); /* TDCV read-only */
            else *p = v;
            update_node(e);
        }
        return;
    }
    if (r == MCP_C1TSCON) {
        uint32_t before = creg(e, MCP_C1TSCON);
        uint32_t tbc = tbc_now(e);
        *p = v;
        uint32_t after = creg(e, MCP_C1TSCON);
        if ((before ^ after) & (MCP_TSCON_TBCEN | 0x3FF)) {
            e->tbc_frozen = tbc;
            e->tbc_origin = e->now;
        }
        return;
    }
    if (r == MCP_C1TBC) {
        if (!(creg(e, MCP_C1TSCON) & MCP_TSCON_TBCEN)) {
            *p = v;
            e->tbc_frozen = creg(e, MCP_C1TBC);
        }
        return;
    }
    if (r == MCP_C1INT) {
        if (b < 2) {
            uint8_t clr = (uint8_t)(b == 0 ? (MCP_INT_CLEARABLE & 0xFF) : (MCP_INT_CLEARABLE >> 8));
            *p = (uint8_t)(*p & (v | (uint8_t)~clr));
        } else {
            *p = v;
        }
        return;
    }
    if (r == MCP_C1BDIAG0 || r == MCP_C1BDIAG1) {
        *p = v;
        return;
    }
    if (r == MCP_C1TEFCON) {
        if (b == 0) {
            *p = cfg ? v : (uint8_t)((*p & MCP_FIFO_RXTSEN) | (v & ~MCP_FIFO_RXTSEN));
        } else if (b == 1) {
            if ((v & 0x01) && e->tef.count) { /* UINC */
                e->tef.tail = (uint8_t)((e->tef.tail + 1) % e->tef.depth);
                e->tef.count--;
            }
            if (v & 0x04) { /* FRESET */
                e->tef.head = e->tef.tail = e->tef.count = 0;
            }
        } else if (b == 3 && cfg) {
            *p = v;
        }
        return;
    }
    if (r == MCP_C1TEFSTA) {
        if (b == 0) *p = (uint8_t)(*p & (v | ~MCP_STA_RXOVIF));
        return;
    }
    if (r >= MCP_C1TXQCON && r < MCP_C1FLTCON(0)) {
        int n = (r - MCP_C1TXQCON) / 12;
        int kind = ((r - MCP_C1TXQCON) % 12) / 4; /* 0 CON, 1 STA, 2 UA */
        mcp_emu_fifo_t *f = &e->fifo[n];
        if (kind == 0) {
            if (b == 0) {
                /* RXTSEN, RTREN, TXEN are configuration-only; TXQ always reads TXEN=1 */
                *p = cfg ? (uint8_t)(n == 0 ? (v | 0x80) : v) : (uint8_t)((*p & 0xE0) | (v & 0x1F));
            } else if (b == 1) {
                if (cfg) return;
                if ((v & 0x01) && f->depth) { /* UINC */
                    if (f->tx) {
                        if (f->count < f->depth) {
                            f->head = (uint8_t)((f->head + 1) % f->depth);
                            f->count++;
                        }
                    } else if (f->count) {
                        f->tail = (uint8_t)((f->tail + 1) % f->depth);
                        f->count--;
                    }
                }
                if ((v & 0x02) && f->tx && f->count) { /* TXREQ */
                    if (!f->txreq) f->txreq_time = e->now;
                    f->txreq = true;
                }
                if (v & 0x04) { /* FRESET */
                    f->head = f->tail = f->count = 0;
                    f->txreq = false;
                }
            } else if (b == 2) {
                *p = v;
            } else if (b == 3 && cfg) {
                *p = v;
            }
        } else if (kind == 1 && b == 0) {
            *p = (uint8_t)(*p & (v | (uint8_t)~(MCP_STA_RXOVIF | MCP_STA_TXATIF)));
        }
        return;
    }
    if (r >= MCP_C1FLTCON(0) && r < MCP_C1FLTOBJ(0)) {
        *p = v;
        return;
    }
    if (r >= MCP_C1FLTOBJ(0) && r < MCP_CTRL_END) {
        int k = (r - MCP_C1FLTOBJ(0)) / 8;
        if (!(e->ctrl[MCP_C1FLTCON(0) + k] & MCP_FLT_EN)) *p = v; /* only while filter disabled */
        return;
    }
    /* read-only / unimplemented: ignore */
}

static void write_sfr_byte(mcp_emu_t *e, uint16_t a, uint8_t v) {
    uint16_t r = a & ~3u;
    unsigned b = a & 3u;
    uint8_t *p = &e->sfr[a - MCP_SFR_START];
    switch (r) {
    case MCP_OSC:
        if (b == 0) *p = (uint8_t)(v & 0x7D);
        break;
    case MCP_IOCON:
        if (b != 2) *p = v;
        break;
    case MCP_CRC:
        if (b == 2) *p = (uint8_t)(*p & v & 0x03);
        else if (b == 3) *p = (uint8_t)(v & 0x03);
        break;
    case MCP_ECCCON: *p = v; break;
    case MCP_ECCSTAT:
        if (b == 0) *p = (uint8_t)(*p & v);
        break;
    default: break; /* DEVID read-only */
    }
}

static void ram_mark_word(mcp_emu_t *e, uint32_t off) {
    uint32_t w = off >> 2;
    if (w < MCP_RAM_SIZE / 4) e->ram_init_mask[w >> 3] |= (uint8_t)(1u << (w & 7));
}

static bool ram_word_inited(const mcp_emu_t *e, uint32_t off) {
    uint32_t w = off >> 2;
    return w < MCP_RAM_SIZE / 4 && (e->ram_init_mask[w >> 3] & (1u << (w & 7))) != 0;
}

static void write_byte(mcp_emu_t *e, uint16_t a, uint8_t v) {
    if (a < MCP_CTRL_END) write_ctrl_byte(e, a, v);
    else if (a >= MCP_RAM_START && a < MCP_RAM_START + MCP_RAM_SIZE) {
        uint32_t off = (uint32_t)(a - MCP_RAM_START);
        e->ram[off] = v;
        ram_mark_word(e, off);
    } else if (a >= MCP_SFR_START && a < MCP_SFR_END) write_sfr_byte(e, a, v);
}

static uint8_t read_byte(mcp_emu_t *e, uint16_t a) {
    if (a < MCP_CTRL_END) return e->ctrl[a];
    if (a >= MCP_RAM_START && a < MCP_RAM_START + MCP_RAM_SIZE) {
        uint32_t off = (uint32_t)(a - MCP_RAM_START);
        if (e->errata_ram_ecc && (sreg(e, MCP_ECCCON) & MCP_ECCCON_ECCEN)) {
            if (!ram_word_inited(e, off) || e->errata_inject_ecc_ded) {
                uint32_t st = sreg(e, MCP_ECCSTAT);
                st = (st & 0x0000FFFFu) | MCP_ECCSTAT_DEDIF | (((uint32_t)a & 0xFFFu) << MCP_ECCSTAT_ERRADDR_SHIFT);
                sreg_set(e, MCP_ECCSTAT, st);
                creg_set(e, MCP_C1INT, creg(e, MCP_C1INT) | MCP_INT_ECCIF);
                e->errata_inject_ecc_ded = false;
            }
        }
        return e->ram[off];
    }
    if (a >= MCP_SFR_START && a < MCP_SFR_END) return e->sfr[a - MCP_SFR_START];
    return 0;
}

static bool spi_clk_violated(mcp_emu_t *e) {
    if (!e->errata_check_spi_clk || e->spi_hz == 0) return false;
    uint32_t max_hz = (uint32_t)(((uint64_t)e->sysclk * 85u) / 200u);
    return e->spi_hz > max_hz;
}

static void osc_check_delay(mcp_emu_t *e, uint16_t addr, size_t len) {
    if (e->osc_delay_rem == 0) return;
    if (addr < MCP_OSC + 4 && addr + len > MCP_OSC) {
        if (--e->osc_delay_rem == 0) {
            sreg_set(e, MCP_OSC, sreg(e, MCP_OSC) | MCP_OSC_OSCRDY | MCP_OSC_SCLKRDY);
        }
    }
}

static void check_write_errata(mcp_emu_t *e, uint8_t ins, uint16_t addr, const uint8_t *data, size_t len) {
    if (e->errata_require_safe_cfg && ins == MCP_INS_WRITE) {
        for (size_t i = 0; i < len; i++) {
            uint16_t r = (uint16_t)((addr + i) & ~3u);
            if (r == MCP_IOCON || r == MCP_C1NBTCFG || r == MCP_C1DBTCFG) {
                e->errata_unsafe_cfg_writes++;
                break;
            }
        }
    }
    if (e->errata_check_fifo_byte1 && !in_config(e) && len > 1) {
        for (size_t i = 0; i < len; i++) {
            uint16_t a = (uint16_t)(addr + i);
            uint16_t r = a & ~3u;
            unsigned b = a & 3u;
            bool is_fifo_con = (r == MCP_C1TEFCON) ||
                               (r >= MCP_C1TXQCON && r < MCP_C1FLTCON(0) && (((r - MCP_C1TXQCON) % 12) == 0));
            if (is_fifo_con && b == 1 && (data[i] & 0x03u)) {
                e->errata_fifo_wide_writes++;
                break;
            }
        }
    }
}

static void crc_error(mcp_emu_t *e, bool format) {
    uint32_t c = sreg(e, MCP_CRC) | (format ? MCP_CRC_FERRIF : MCP_CRC_CRCERRIF);
    sreg_set(e, MCP_CRC, c);
    creg_set(e, MCP_C1INT, creg(e, MCP_C1INT) | MCP_INT_SPICRCIF);
}

int mcp_emu_spi(mcp_emu_t *e, const uint8_t *tx, uint8_t *rx, size_t n) {
    memset(rx, 0, n);
    e->spi_transactions++;
    if (n < 2) return 0;
    uint8_t ins = tx[0] >> 4;
    uint16_t addr = (uint16_t)(((tx[0] & 0x0F) << 8) | tx[1]);
    refresh(e);
    switch (ins) {
    case MCP_INS_RESET:
        reset_regs(e);
        update_node(e);
        break;
    case MCP_INS_READ:
        for (size_t i = 2; i < n; i++) rx[i] = read_byte(e, (uint16_t)(addr + (i - 2)));
        osc_check_delay(e, addr, n - 2);
        if (spi_clk_violated(e) && n > 2) {
            rx[2] ^= 0x01;
            e->errata_spi_clk_violations++;
        }
        if (e->fault_corrupt_next_read && n > 2) {
            rx[2] ^= 0x01;
            e->fault_corrupt_next_read = false;
        }
        break;
    case MCP_INS_WRITE:
        check_write_errata(e, ins, addr, tx + 2, n - 2);
        for (size_t i = 2; i < n; i++) write_byte(e, (uint16_t)(addr + (i - 2)), tx[i]);
        break;
    case MCP_INS_READ_CRC: {
        if (n < 5) break;
        bool ram = addr >= MCP_RAM_START && addr < MCP_RAM_START + MCP_RAM_SIZE;
        size_t len = ram ? (size_t)tx[2] * 4 : tx[2];
        if (len + 5 != n) {
            crc_error(e, true);
            break;
        }
        uint8_t buf[3 + 256];
        memcpy(buf, tx, 3);
        for (size_t i = 0; i < len; i++) buf[3 + i] = rx[3 + i] = read_byte(e, (uint16_t)(addr + i));
        osc_check_delay(e, addr, len);
        uint16_t crc = ca_crc16_mcp(buf, 3 + len, 0xFFFF);
        if (spi_clk_violated(e) && len > 0) {
            rx[3] ^= 0x01;
            e->errata_spi_clk_violations++;
        }
        if (e->fault_corrupt_next_read) {
            rx[3] ^= 0x01;
            e->fault_corrupt_next_read = false;
        }
        rx[3 + len] = (uint8_t)(crc >> 8);
        rx[4 + len] = (uint8_t)crc;
        break;
    }
    case MCP_INS_WRITE_CRC: {
        if (n < 5) break;
        bool ram = addr >= MCP_RAM_START && addr < MCP_RAM_START + MCP_RAM_SIZE;
        size_t len = ram ? (size_t)tx[2] * 4 : tx[2];
        if (len + 5 != n) {
            crc_error(e, true);
            break;
        }
        uint16_t crc = ca_crc16_mcp(tx, 3 + len, 0xFFFF);
        if (crc != (uint16_t)((tx[3 + len] << 8) | tx[4 + len])) {
            crc_error(e, false);
            break;
        }
        check_write_errata(e, ins, addr, tx + 3, len);
        for (size_t i = 0; i < len; i++) write_byte(e, (uint16_t)(addr + i), tx[3 + i]);
        break;
    }
    case MCP_INS_WRITE_SAFE: {
        if (n != 8) {
            crc_error(e, true);
            break;
        }
        uint16_t crc = ca_crc16_mcp(tx, 6, 0xFFFF);
        if (crc != (uint16_t)((tx[6] << 8) | tx[7])) {
            crc_error(e, false);
            break;
        }
        check_write_errata(e, ins, addr, tx + 2, 4);
        for (size_t i = 0; i < 4; i++) write_byte(e, (uint16_t)(addr + i), tx[2 + i]);
        break;
    }
    default: break;
    }
    if (mcp_emu_opmode(e) == MCP_MODE_INT_LOOPBACK) mcp_emu_service(e);
    sync(e);
    return 0;
}
