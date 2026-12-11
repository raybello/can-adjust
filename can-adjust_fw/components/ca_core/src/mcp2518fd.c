/*
 * MCP2518FD driver. See include/ca/mcp2518fd.h.
 *
 * SPI usage is optimised for low latency: status+user-address registers are
 * read in one transaction, message objects are read with header+8 bytes first
 * and only the remainder for longer FD payloads, and UINC/TXREQ are set with
 * single-byte writes.
 */
#include "ca/mcp2518fd.h"

#define TAG "mcp"

#define RX_FIFO 1
#define MAX_XFER (2 + 12 + 64 + 4)

static int xfer(mcp_t *m, const uint8_t *tx, uint8_t *rx, size_t n) {
    int r = m->spi.xfer(m->spi.ctx, tx, rx, n);
    return r == 0 ? CA_OK : CA_ERR_IO;
}

static void cmd(uint8_t *b, uint8_t ins, uint16_t addr) {
    b[0] = (uint8_t)((ins << 4) | ((addr >> 8) & 0x0F));
    b[1] = (uint8_t)addr;
}

int mcp_read(mcp_t *m, uint16_t addr, uint8_t *buf, size_t n) {
    uint8_t tx[MAX_XFER] = {0}, rx[MAX_XFER];
    if (n + 2 > sizeof tx) return CA_ERR_INVALID;
    cmd(tx, MCP_INS_READ, addr);
    int r = xfer(m, tx, rx, n + 2);
    if (r == CA_OK) memcpy(buf, rx + 2, n);
    return r;
}

int mcp_write(mcp_t *m, uint16_t addr, const uint8_t *buf, size_t n) {
    uint8_t tx[MAX_XFER], rx[MAX_XFER];
    if (n + 2 > sizeof tx) return CA_ERR_INVALID;
    cmd(tx, MCP_INS_WRITE, addr);
    memcpy(tx + 2, buf, n);
    return xfer(m, tx, rx, n + 2);
}

int mcp_read32(mcp_t *m, uint16_t addr, uint32_t *v) {
    uint8_t b[4];
    int r = mcp_read(m, addr, b, 4);
    if (r == CA_OK) *v = ca_rd_u32le(b);
    return r;
}

int mcp_write32(mcp_t *m, uint16_t addr, uint32_t v) {
    uint8_t b[4];
    ca_wr_u32le(b, v);
    return mcp_write(m, addr, b, 4);
}

/* READ_CRC: cmd(2) + len(1) + data(n) + crc(2). CRC covers cmd, len and data. */
int mcp_read_crc(mcp_t *m, uint16_t addr, uint8_t *buf, uint8_t n) {
    uint8_t tx[MAX_XFER] = {0}, rx[MAX_XFER];
    if ((size_t)n + 5 > sizeof tx || n == 0) return CA_ERR_INVALID;
    cmd(tx, MCP_INS_READ_CRC, addr);
    bool ram = addr >= MCP_RAM_START && addr < MCP_RAM_START + MCP_RAM_SIZE;
    if (ram && (n & 3)) return CA_ERR_INVALID;
    tx[2] = ram ? (uint8_t)(n / 4) : n; /* N: words for RAM, bytes for SFRs */
    size_t total = 3 + n + 2;
    int r = xfer(m, tx, rx, total);
    if (r != CA_OK) return r;
    uint8_t chk[3 + 64];
    memcpy(chk, tx, 3);
    memcpy(chk + 3, rx + 3, n);
    uint16_t crc = ca_crc16_mcp(chk, 3 + n, 0xFFFF);
    uint16_t got = (uint16_t)((rx[3 + n] << 8) | rx[3 + n + 1]);
    if (crc != got) {
        m->stats.spi_crc_errors++;
        return CA_ERR_CRC;
    }
    memcpy(buf, rx + 3, n);
    return CA_OK;
}

/* WRITE_CRC: cmd(2) + len(1) + data(n) + crc(2). CRC covers cmd, len and data. */
int mcp_write_crc(mcp_t *m, uint16_t addr, const uint8_t *buf, uint8_t n) {
    uint8_t tx[MAX_XFER] = {0}, rx[MAX_XFER];
    if ((size_t)n + 5 > sizeof tx || n == 0) return CA_ERR_INVALID;
    bool ram = addr >= MCP_RAM_START && addr < MCP_RAM_START + MCP_RAM_SIZE;
    if (ram && (n & 3)) return CA_ERR_INVALID;
    cmd(tx, MCP_INS_WRITE_CRC, addr);
    tx[2] = ram ? (uint8_t)(n / 4) : n; /* N: words for RAM, bytes for SFRs */
    memcpy(tx + 3, buf, n);
    uint16_t crc = ca_crc16_mcp(tx, (size_t)3 + n, 0xFFFF);
    tx[3 + n] = (uint8_t)(crc >> 8);
    tx[4 + n] = (uint8_t)crc;
    return xfer(m, tx, rx, (size_t)3 + n + 2);
}

/* WRITE_SAFE: cmd(2) + data(4) + crc(2); chip drops the write on CRC mismatch. */
int mcp_write_safe32(mcp_t *m, uint16_t addr, uint32_t v) {
    uint8_t tx[8], rx[8];
    cmd(tx, MCP_INS_WRITE_SAFE, addr);
    ca_wr_u32le(tx + 2, v);
    uint16_t crc = ca_crc16_mcp(tx, 6, 0xFFFF);
    tx[6] = (uint8_t)(crc >> 8);
    tx[7] = (uint8_t)crc;
    return xfer(m, tx, rx, 8);
}

int mcp_reset(mcp_t *m) {
    uint8_t tx[2] = {0, 0}, rx[2];
    return xfer(m, tx, rx, 2);
}

uint32_t mcp_max_spi_hz(uint32_t sysclk_hz) {
    /* DS80000789 / DS20006027: SPI SCK <= 0.85 * (SYSCLK / 2) */
    return (uint32_t)(((uint64_t)sysclk_hz * 85u) / 200u);
}

/* ------------------------------------------------------------- bit timing */
int mcp_bittiming_calc(uint32_t sysclk, uint32_t bps, uint16_t sp, bool data, mcp_bt_t *out) {
    if (!bps || !sysclk || sp < 500 || sp > 950) return CA_ERR_INVALID;
    const uint32_t max_tseg1 = data ? 32 : 256, max_tseg2 = data ? 16 : 128;
    for (uint32_t brp = 1; brp <= 256; brp++) {
        if (sysclk % (brp * bps)) continue;
        uint32_t tq = sysclk / (brp * bps);
        if (tq < 5) break;
        uint32_t tseg2 = (tq * (1000u - sp) + 500u) / 1000u;
        if (tseg2 < 1) tseg2 = 1;
        uint32_t tseg1 = tq - 1u - tseg2;
        if (tseg1 < 1 || tseg1 > max_tseg1 || tseg2 > max_tseg2) continue;
        out->brp = (uint16_t)brp;
        out->tseg1 = (uint16_t)tseg1;
        out->tseg2 = (uint16_t)tseg2;
        out->sjw = (uint16_t)tseg2;
        return CA_OK;
    }
    return CA_ERR_INVALID;
}

/* ---------------------------------------------------------------- control */
static uint8_t op_to_mode(const mcp_cfg_t *c, mcp_op_t op) {
    switch (op) {
    case MCP_OP_NORMAL: return c->fd ? MCP_MODE_NORMAL_FD : MCP_MODE_NORMAL_20;
    case MCP_OP_LISTEN_ONLY: return MCP_MODE_LISTEN_ONLY;
    case MCP_OP_INT_LOOPBACK: return MCP_MODE_INT_LOOPBACK;
    case MCP_OP_EXT_LOOPBACK: return MCP_MODE_EXT_LOOPBACK;
    case MCP_OP_SLEEP: return MCP_MODE_SLEEP;
    default: return MCP_MODE_CONFIG;
    }
}

int mcp_get_opmode(mcp_t *m, uint8_t *mode) {
    uint8_t b;
    int r = mcp_read(m, MCP_C1CON + 2, &b, 1);
    if (r == CA_OK) *mode = (uint8_t)((b >> 5) & 7);
    return r;
}

static int request_mode(mcp_t *m, uint8_t mode) {
    uint8_t b = (uint8_t)(mode & 7); /* byte 3 of C1CON: REQOP[2:0] in bits 0..2, ABAT bit 3, TXBWS bits 4..7 */
    int r = mcp_write(m, MCP_C1CON + 3, &b, 1);
    if (r) return r;
    for (int i = 0; i < 200; i++) {
        uint8_t cur;
        r = mcp_get_opmode(m, &cur);
        if (r) return r;
        if (cur == mode) {
            m->opmode = mode;
            return CA_OK;
        }
    }
    CA_LOGW(TAG, "bus%u: mode %u not reached", m->bus, mode);
    return CA_ERR_TIMEOUT;
}

int mcp_set_op(mcp_t *m, mcp_op_t op) {
    m->cfg.op = op;
    return request_mode(m, op_to_mode(&m->cfg, op));
}

int mcp_init(mcp_t *m, const mcp_spi_t *spi, uint8_t bus) {
    memset(m, 0, sizeof *m);
    m->spi = *spi;
    m->bus = bus;
    int r = mcp_reset(m);
    if (r) return r;
    uint32_t osc = 0;
    for (int i = 0; i < 100; i++) {
        r = mcp_read32(m, MCP_OSC, &osc);
        if (r) return r;
        if (osc & MCP_OSC_OSCRDY) break;
    }
    if (!(osc & MCP_OSC_OSCRDY)) {
        CA_LOGE(TAG, "bus%u: oscillator not ready (OSC=%08x)", bus, (unsigned)osc);
        return CA_ERR_IO;
    }
    uint32_t con = 0;
    r = mcp_read32(m, MCP_C1CON, &con);
    if (r) return r;
    if (((con >> MCP_CON_OPMOD_SHIFT) & 7) != MCP_MODE_CONFIG) {
        CA_LOGE(TAG, "bus%u: not in config after reset (C1CON=%08x)", bus, (unsigned)con);
        return CA_ERR_IO;
    }
    mcp_read32(m, MCP_DEVID, &m->devid);
    m->opmode = MCP_MODE_CONFIG;
    m->ready = true;
    return CA_OK;
}

static int ram_init(mcp_t *m) {
    /* Initialise RAM before enabling ECC (avoids spurious ECC errors). */
    uint8_t zero[64] = {0};
    for (uint16_t a = 0; a < MCP_RAM_SIZE; a += sizeof zero) {
        int r = mcp_write(m, (uint16_t)(MCP_RAM_START + a), zero, sizeof zero);
        if (r) return r;
    }
    return mcp_write32(m, MCP_ECCCON, MCP_ECCCON_ECCEN);
}

int mcp_configure(mcp_t *m, const mcp_cfg_t *cfg_in) {
    mcp_cfg_t c = *cfg_in;
    if (!c.sysclk_hz) c.sysclk_hz = 40000000;
    if (!c.nominal_sp_permille) c.nominal_sp_permille = 800;
    if (!c.data_sp_permille) c.data_sp_permille = 750;
    if (!c.data_bps) c.data_bps = c.nominal_bps;
    int r = request_mode(m, MCP_MODE_CONFIG);
    if (r) return r;

    mcp_bt_t nb, db;
    if (mcp_bittiming_calc(c.sysclk_hz, c.nominal_bps, c.nominal_sp_permille, false, &nb)) return CA_ERR_INVALID;
    if (c.fd && mcp_bittiming_calc(c.sysclk_hz, c.data_bps, c.data_sp_permille, true, &db)) return CA_ERR_INVALID;
    if (!c.fd) db = (mcp_bt_t){1, 15, 4, 4};

    /* Oscillator: no PLL, SYSCLK = crystal */
    if ((r = mcp_write32(m, MCP_OSC, 0))) return r;
    if ((r = ram_init(m))) return r;
    /* INT0 = TX interrupt, INT1 = RX interrupt (PM=0), push-pull */
    if ((r = mcp_write_safe32(m, MCP_IOCON, 0))) return r;

    uint32_t con = MCP_CON_RESET;
    con &= ~((7u << MCP_CON_REQOP_SHIFT) | MCP_CON_PXEDIS);
    con |= (MCP_MODE_CONFIG << MCP_CON_REQOP_SHIFT) | MCP_CON_ISOCRCEN | MCP_CON_STEF | MCP_CON_TXQEN;
    if (c.one_shot) con |= MCP_CON_RTXAT; /* restricted retransmission; TXAT=0 => one shot */
    else con &= ~MCP_CON_RTXAT;            /* unlimited retransmission */
    if ((r = mcp_write32(m, MCP_C1CON, con))) return r;
    if ((r = mcp_write_safe32(m, MCP_C1NBTCFG, MCP_NBTCFG(nb.brp - 1, nb.tseg1 - 1, nb.tseg2 - 1, nb.sjw - 1)))) return r;
    if ((r = mcp_write_safe32(m, MCP_C1DBTCFG, MCP_DBTCFG(db.brp - 1, db.tseg1 - 1, db.tseg2 - 1, db.sjw - 1)))) return r;
    uint32_t tdco = (uint32_t)(db.brp * db.tseg1) & 0x7F;
    uint32_t tdc = c.fd && c.data_bps >= 1000000 ? ((MCP_TDC_MODE_AUTO << MCP_TDC_MODE_SHIFT) | (tdco << MCP_TDC_TDCO_SHIFT)) : 0;
    if ((r = mcp_write32(m, MCP_C1TDC, tdc | MCP_TDC_EDGFLTEN))) return r;
    /* 1 MHz time base: TBCPRE = sysclk/1MHz - 1 */
    if ((r = mcp_write32(m, MCP_C1TSCON, MCP_TSCON_TBCEN | ((c.sysclk_hz / 1000000u - 1u) & 0x3FF)))) return r;

    /* RAM plan (bytes). FIFOs 2..31 keep their reset size (1 x 8 B + 8 B header =
     * 16 B each, 480 B total) because the controller allocates every FIFO.
     *   FD : TEF 8x12  + TXQ 6x72  + RX 13x76 + 480 = 1996 <= 2048
     *   2.0: TEF 12x12 + TXQ 16x16 + RX 32x20 + 480 = 1520 <= 2048 */
    uint32_t pl = c.fd ? 7u : 0u;
    uint32_t tef_depth = c.fd ? 8 : 12, txq_depth = c.fd ? 6 : 16, rx_depth = c.fd ? 13 : 32;
    m->tx_payload = m->rx_payload = (uint8_t)mcp_plsize_bytes(pl);
    m->rx_obj_size = (uint8_t)(12 + m->rx_payload);
    if ((r = mcp_write32(m, MCP_C1TEFCON, ((tef_depth - 1) << MCP_FIFO_FSIZE_SHIFT) | MCP_FIFO_RXTSEN))) return r;
    if ((r = mcp_write32(m, MCP_C1TXQCON,
                         (pl << MCP_FIFO_PLSIZE_SHIFT) | ((txq_depth - 1) << MCP_FIFO_FSIZE_SHIFT) |
                             ((c.one_shot ? 0u : 3u) << MCP_FIFO_TXAT_SHIFT) | (1u << MCP_FIFO_TXPRI_SHIFT))))
        return r;
    if ((r = mcp_write32(m, MCP_C1FIFOCON(RX_FIFO),
                         (pl << MCP_FIFO_PLSIZE_SHIFT) | ((rx_depth - 1) << MCP_FIFO_FSIZE_SHIFT) | MCP_FIFO_RXTSEN |
                             MCP_FIFO_TFNRFNIE | MCP_FIFO_RXOVIE)))
        return r;
    /* Filter 0: accept everything (std+ext) into FIFO1 */
    uint8_t fc = 0;
    if ((r = mcp_write(m, MCP_C1FLTCON(0), &fc, 1))) return r;
    if ((r = mcp_write32(m, MCP_C1FLTOBJ(0), 0))) return r;
    if ((r = mcp_write32(m, MCP_C1MASK(0), 0))) return r;
    fc = MCP_FLT_EN | RX_FIFO;
    if ((r = mcp_write(m, MCP_C1FLTCON(0), &fc, 1))) return r;
    /* Interrupts: RX, RX overflow, CAN/system error, invalid message */
    uint32_t ie = (MCP_INT_RXIF | MCP_INT_RXOVIF | MCP_INT_CERRIF | MCP_INT_SERRIF | MCP_INT_IVMIF | MCP_INT_TEFIF)
                  << MCP_INT_IE_SHIFT;
    if ((r = mcp_write32(m, MCP_C1INT, ie))) return r;

    m->cfg = c;
    memset(m->tx_pending_used, 0, sizeof m->tx_pending_used);
    r = request_mode(m, op_to_mode(&c, c.op));
    if (r) return r;
    return mcp_time_sync(m, ca_now_us());
}

int mcp_time_sync(mcp_t *m, uint64_t now_us) {
    uint32_t tbc;
    int r = mcp_read32(m, MCP_C1TBC, &tbc);
    if (r) return r;
    m->sync_tbc = tbc;
    m->sync_us = now_us;
    return CA_OK;
}

static uint64_t tbc_to_us(const mcp_t *m, uint32_t tbc) {
    int32_t d = (int32_t)(tbc - m->sync_tbc);
    return (uint64_t)((int64_t)m->sync_us + d);
}

static uint32_t id_from_obj(uint32_t w0, bool ext) {
    uint32_t sid = w0 & MCP_OBJ_ID_SID_MASK;
    if (!ext) return sid;
    uint32_t eid = (w0 >> MCP_OBJ_ID_EID_SHIFT) & 0x3FFFFu;
    return (sid << 18) | eid;
}

static uint32_t obj_from_id(uint32_t id, bool ext) {
    if (!ext) return id & 0x7FFu;
    return ((id >> 18) & 0x7FFu) | ((id & 0x3FFFFu) << MCP_OBJ_ID_EID_SHIFT);
}

static void flags_from_obj(uint32_t w1, ca_frame_t *f) {
    f->flags = 0;
    if (w1 & MCP_OBJ_FLG_IDE) f->flags |= CA_F_EXT;
    if (w1 & MCP_OBJ_FLG_RTR) f->flags |= CA_F_RTR;
    if (w1 & MCP_OBJ_FLG_FDF) f->flags |= CA_F_FDF;
    if (w1 & MCP_OBJ_FLG_BRS) f->flags |= CA_F_BRS;
    if (w1 & MCP_OBJ_FLG_ESI) f->flags |= CA_F_ESI;
    f->len = ca_dlc_to_len(w1 & 0xF);
    if (!(f->flags & CA_F_FDF) && f->len > 8) f->len = 8;
}

int mcp_rx(mcp_t *m, ca_frame_t *f) {
    uint8_t regs[12];
    int r = mcp_read(m, MCP_C1FIFOCON(RX_FIFO), regs, sizeof regs);
    if (r) return r;
    uint32_t sta = ca_rd_u32le(regs + 4);
    if (sta & MCP_STA_RXOVIF) {
        m->stats.rx_overflows++;
        uint8_t clr = (uint8_t)(sta & ~MCP_STA_RXOVIF);
        mcp_write(m, MCP_C1FIFOSTA(RX_FIFO), &clr, 1);
    }
    if (!(sta & MCP_STA_TFNRFNIF)) return 0;
    uint16_t ua = (uint16_t)(ca_rd_u32le(regs + 8) & 0xFFF);
    uint8_t obj[12 + 64];
    uint16_t base = (uint16_t)(MCP_RAM_START + ua);
    if ((r = mcp_read(m, base, obj, 20))) return r;
    uint32_t w0 = ca_rd_u32le(obj), w1 = ca_rd_u32le(obj + 4), ts = ca_rd_u32le(obj + 8);
    memset(f, 0, sizeof *f);
    flags_from_obj(w1, f);
    if (f->len > m->rx_payload) f->len = m->rx_payload;
    if (f->len > 8 && (r = mcp_read(m, (uint16_t)(base + 20), obj + 20, (size_t)((f->len - 8 + 3) & ~3)))) return r;
    f->id = id_from_obj(w0, f->flags & CA_F_EXT);
    memcpy(f->data, obj + 12, f->len);
    f->bus = m->bus;
    f->ts_us = tbc_to_us(m, ts);
    uint8_t uinc = (uint8_t)(MCP_FIFO_UINC >> 8);
    if ((r = mcp_write(m, (uint16_t)(MCP_C1FIFOCON(RX_FIFO) + 1), &uinc, 1))) return r;
    m->stats.rx_frames++;
    return 1;
}

int mcp_tx(mcp_t *m, const ca_frame_t *f) {
    if (m->opmode == MCP_MODE_CONFIG || m->opmode == MCP_MODE_LISTEN_ONLY || m->opmode == MCP_MODE_SLEEP)
        return CA_ERR_STATE;
    if ((f->flags & CA_F_FDF) && !m->cfg.fd) return CA_ERR_UNSUPPORTED;
    if (f->len > m->tx_payload || (!(f->flags & CA_F_FDF) && f->len > 8)) return CA_ERR_INVALID;
    uint8_t regs[12];
    int r = mcp_read(m, MCP_C1TXQCON, regs, sizeof regs);
    if (r) return r;
    uint32_t sta = ca_rd_u32le(regs + 4);
    if (!(sta & MCP_STA_TFNRFNIF)) return CA_ERR_AGAIN;
    uint16_t ua = (uint16_t)(ca_rd_u32le(regs + 8) & 0xFFF);
    uint8_t len = (f->flags & CA_F_FDF) ? ca_fd_round_len(f->len) : f->len;
    uint8_t obj[8 + 64] = {0};
    bool ext = f->flags & CA_F_EXT;
    uint32_t seq = m->tx_seq++ & 0x7FFFFFu;
    uint32_t w1 = ca_len_to_dlc(len) | (seq << MCP_OBJ_TX_SEQ_SHIFT);
    if (ext) w1 |= MCP_OBJ_FLG_IDE;
    if (f->flags & CA_F_RTR) w1 |= MCP_OBJ_FLG_RTR;
    if (f->flags & CA_F_FDF) w1 |= MCP_OBJ_FLG_FDF;
    if ((f->flags & CA_F_FDF) && (f->flags & CA_F_BRS)) w1 |= MCP_OBJ_FLG_BRS;
    ca_wr_u32le(obj, obj_from_id(f->id, ext));
    ca_wr_u32le(obj + 4, w1);
    memcpy(obj + 8, f->data, f->len);
    if (len > f->len) memset(obj + 8 + f->len, 0xCC, len - f->len); /* FD padding */
    size_t n = 8 + (size_t)((len + 3) & ~3);
    if ((r = mcp_write(m, (uint16_t)(MCP_RAM_START + ua), obj, n))) return r;
    uint8_t go = (uint8_t)((MCP_FIFO_UINC | MCP_FIFO_TXREQ) >> 8);
    if ((r = mcp_write(m, MCP_C1TXQCON + 1, &go, 1))) return r;
    unsigned slot = seq % MCP_TX_TRACK;
    m->tx_pending[slot] = *f;
    m->tx_pending[slot].len = len;
    m->tx_pending_seq[slot] = seq;
    m->tx_pending_used[slot] = true;
    m->stats.tx_frames++;
    return CA_OK;
}

int mcp_tef(mcp_t *m, ca_frame_t *echo) {
    uint8_t regs[12];
    int r = mcp_read(m, MCP_C1TEFCON, regs, sizeof regs);
    if (r) return r;
    uint32_t sta = ca_rd_u32le(regs + 4);
    if (sta & MCP_STA_RXOVIF) {
        uint8_t clr = (uint8_t)(sta & ~MCP_STA_RXOVIF);
        mcp_write(m, MCP_C1TEFSTA, &clr, 1);
    }
    if (!(sta & MCP_STA_TFNRFNIF)) return 0;
    uint16_t ua = (uint16_t)(ca_rd_u32le(regs + 8) & 0xFFF);
    uint8_t obj[12];
    if ((r = mcp_read(m, (uint16_t)(MCP_RAM_START + ua), obj, 12))) return r;
    uint8_t uinc = (uint8_t)(MCP_FIFO_UINC >> 8);
    if ((r = mcp_write(m, MCP_C1TEFCON + 1, &uinc, 1))) return r;
    uint32_t w1 = ca_rd_u32le(obj + 4);
    uint32_t seq = (w1 >> MCP_OBJ_TX_SEQ_SHIFT) & 0x7FFFFFu;
    unsigned slot = seq % MCP_TX_TRACK;
    m->stats.tx_done++;
    if (m->tx_pending_used[slot] && m->tx_pending_seq[slot] == seq) {
        *echo = m->tx_pending[slot];
        m->tx_pending_used[slot] = false;
    } else {
        memset(echo, 0, sizeof *echo);
        flags_from_obj(w1, echo);
        echo->id = id_from_obj(ca_rd_u32le(obj), echo->flags & CA_F_EXT);
    }
    echo->flags |= CA_F_TX;
    echo->bus = m->bus;
    echo->ts_us = tbc_to_us(m, ca_rd_u32le(obj + 8));
    return 1;
}

int mcp_poll_status(mcp_t *m) {
    uint32_t inten, trec;
    int r = mcp_read32(m, MCP_C1INT, &inten);
    if (r) return r;
    if ((r = mcp_read32(m, MCP_C1TREC, &trec))) return r;
    m->stats.tec = (uint8_t)(trec >> 8);
    m->stats.rec = (uint8_t)trec;
    m->stats.state = (trec & MCP_TREC_TXBO) ? 3 : (trec & (MCP_TREC_TXBP | MCP_TREC_RXBP)) ? 2 : (trec & MCP_TREC_EWARN) ? 1 : 0;
    uint32_t clear = 0;
    if (inten & MCP_INT_CERRIF) {
        m->stats.can_errors++;
        clear |= MCP_INT_CERRIF;
    }
    if (inten & MCP_INT_SERRIF) {
        m->stats.sys_errors++;
        clear |= MCP_INT_SERRIF;
    }
    if (inten & MCP_INT_IVMIF) {
        m->stats.can_errors++;
        clear |= MCP_INT_IVMIF;
    }
    if (inten & MCP_INT_ECCIF) {
        m->stats.sys_errors++;
        uint8_t clr = 0; /* clear SECIF (bit 1) and DEDIF (bit 2) */
        mcp_write(m, MCP_ECCSTAT, &clr, 1);
    }
    if (inten & MCP_INT_SPICRCIF) {
        m->stats.spi_crc_errors++;
        uint8_t clr = 0; /* clear CRCERRIF (bit 16) and FERRIF (bit 17) */
        mcp_write(m, MCP_CRC + 2, &clr, 1);
    }
    if (clear) {
        uint8_t lo[2] = {(uint8_t)(~clear), (uint8_t)(~clear >> 8)};
        if ((r = mcp_write(m, MCP_C1INT, lo, 2))) return r;
    }
    if (m->stats.state == 3 && m->opmode != MCP_MODE_CONFIG) {
        /* Bus-off: controller recovers automatically after 128x11 recessive bits. */
    }
    return CA_OK;
}

int mcp_abort_tx(mcp_t *m) {
    uint8_t b3 = MCP_CON_ABAT >> 24 | (m->opmode & 7);
    int r = mcp_write(m, MCP_C1CON + 3, &b3, 1);
    memset(m->tx_pending_used, 0, sizeof m->tx_pending_used);
    return r;
}
