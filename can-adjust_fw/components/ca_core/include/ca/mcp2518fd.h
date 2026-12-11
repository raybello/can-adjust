/*
 * MCP2518FD CAN FD controller driver (SPI). Hardware-independent: the SPI
 * transfer function is injected, so the same driver runs against the real
 * chip and against the register-level emulator.
 */
#pragma once
#include "ca/common.h"
#include "ca/mcp2518fd_regs.h"

typedef struct {
    /* Full-duplex transfer with CS asserted for the whole transaction. */
    int (*xfer)(void *ctx, const uint8_t *tx, uint8_t *rx, size_t n);
    void *ctx;
} mcp_spi_t;

typedef enum {
    MCP_OP_NORMAL = 0, /* Normal FD or Normal 2.0 depending on fd */
    MCP_OP_LISTEN_ONLY,
    MCP_OP_INT_LOOPBACK,
    MCP_OP_EXT_LOOPBACK,
    MCP_OP_CONFIG,
    MCP_OP_SLEEP,
} mcp_op_t;

typedef struct {
    uint32_t sysclk_hz;   /* 40 MHz crystal on can-adjust */
    uint32_t nominal_bps; /* 125k..1M */
    uint32_t data_bps;    /* FD data phase; ignored when !fd */
    bool fd;
    uint16_t nominal_sp_permille; /* default 800 */
    uint16_t data_sp_permille;    /* default 750 */
    mcp_op_t op;
    bool one_shot; /* disable retransmission */
} mcp_cfg_t;

typedef struct {
    uint16_t brp, tseg1, tseg2, sjw; /* actual values (not minus one) */
} mcp_bt_t;

typedef struct {
    uint32_t rx_frames, tx_frames, tx_done, rx_overflows, spi_crc_errors, can_errors, sys_errors;
    uint8_t tec, rec;
    uint8_t state; /* 0 error-active, 1 warning, 2 passive, 3 bus-off */
} mcp_stats_t;

#define MCP_TX_TRACK 16

typedef struct {
    mcp_spi_t spi;
    mcp_cfg_t cfg;
    bool ready;
    uint8_t opmode; /* current MCP_MODE_* */
    uint8_t tx_payload, rx_payload; /* configured payload sizes */
    uint8_t rx_obj_size;
    /* time base */
    uint32_t sync_tbc;
    uint64_t sync_us;
    /* TX tracking for echo frames (by sequence number) */
    uint32_t tx_seq;
    ca_frame_t tx_pending[MCP_TX_TRACK];
    uint32_t tx_pending_seq[MCP_TX_TRACK];
    bool tx_pending_used[MCP_TX_TRACK];
    mcp_stats_t stats;
    uint32_t devid;
    uint8_t bus; /* ca_bus_t stamped on received frames */
} mcp_t;

/* Pure bit-timing calculator. Returns CA_OK or CA_ERR_INVALID. */
int mcp_bittiming_calc(uint32_t sysclk, uint32_t bps, uint16_t sp_permille, bool data_phase, mcp_bt_t *out);
/* Maximum safe SPI SCK frequency for a given SYSCLK (0.85 x SYSCLK/2, ERRATA-01). */
uint32_t mcp_max_spi_hz(uint32_t sysclk_hz);

/* Raw register access (used by driver, tests, and HIL checks). */
int mcp_read(mcp_t *m, uint16_t addr, uint8_t *buf, size_t n);
int mcp_write(mcp_t *m, uint16_t addr, const uint8_t *buf, size_t n);
int mcp_read32(mcp_t *m, uint16_t addr, uint32_t *v);
int mcp_write32(mcp_t *m, uint16_t addr, uint32_t v);
int mcp_read_crc(mcp_t *m, uint16_t addr, uint8_t *buf, uint8_t n); /* CA_ERR_CRC on mismatch */
int mcp_write_crc(mcp_t *m, uint16_t addr, const uint8_t *buf, uint8_t n);
int mcp_write_safe32(mcp_t *m, uint16_t addr, uint32_t v);

int mcp_reset(mcp_t *m);
int mcp_init(mcp_t *m, const mcp_spi_t *spi, uint8_t bus);
int mcp_configure(mcp_t *m, const mcp_cfg_t *cfg);
int mcp_set_op(mcp_t *m, mcp_op_t op);
int mcp_get_opmode(mcp_t *m, uint8_t *mode);

/* Returns 1 when a frame was read, 0 when the RX FIFO is empty, <0 on error. */
int mcp_rx(mcp_t *m, ca_frame_t *f);
/* Queue a frame. CA_ERR_AGAIN when the TX queue is full. */
int mcp_tx(mcp_t *m, const ca_frame_t *f);
/* Drain the TX event FIFO; writes completed frames (with TX timestamp) to echo.
 * Returns 1 when a frame was produced, 0 when empty. */
int mcp_tef(mcp_t *m, ca_frame_t *echo);
/* Refresh error counters / flags into m->stats; clears sticky error flags. */
int mcp_poll_status(mcp_t *m);
/* Re-synchronise the controller time base with the host clock. */
int mcp_time_sync(mcp_t *m, uint64_t now_us);
/* Abort all pending transmissions. */
int mcp_abort_tx(mcp_t *m);
