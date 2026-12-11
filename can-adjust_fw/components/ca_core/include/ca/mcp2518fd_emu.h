/*
 * Register-level MCP2518FD emulator.
 *
 * Implements the SPI instruction set (RESET/READ/WRITE/READ_CRC/WRITE_CRC/
 * WRITE_SAFE), the CAN FD controller SFRs, 2 KB message RAM with TEF/TXQ/
 * FIFO allocation, filters/masks, operating modes, the time-base counter,
 * error counters with bus-off, and INT0/INT1 pin behaviour. It attaches to a
 * vbus segment as a node. The real driver runs unmodified against it.
 */
#pragma once
#include "ca/common.h"
#include "ca/mcp2518fd_regs.h"
#include "ca/vbus.h"

#define MCP_EMU_FIFOS 32 /* 0 = TXQ, 1..31 FIFOs */

typedef void (*mcp_emu_pin_fn)(void *ctx, int pin, bool asserted);

typedef struct {
    uint16_t base;     /* RAM offset */
    uint8_t depth;
    uint8_t obj_size;
    uint8_t head, tail, count;
    bool tx;
    bool txreq;
    uint64_t txreq_time;
} mcp_emu_fifo_t;

typedef struct {
    uint8_t ctrl[MCP_CTRL_END];
    uint8_t ram[MCP_RAM_SIZE];
    uint8_t sfr[MCP_SFR_END - MCP_SFR_START];
    mcp_emu_fifo_t fifo[MCP_EMU_FIFOS];
    mcp_emu_fifo_t tef;
    bool ram_overflow;
    uint32_t sysclk;
    uint64_t now;
    uint64_t tbc_origin;
    uint32_t tbc_frozen;
    uint16_t tec, rec;
    bool busoff;
    uint64_t busoff_until;
    vbus_node_t node;
    vbus_t *bus;
    mcp_emu_pin_fn pin_cb;
    void *pin_ctx;
    bool pin_state[2];
    /* faults */
    bool fault_corrupt_next_read;
    /* errata modelling & checking hooks (see docs/ERRATA.md) */
    uint32_t spi_hz;                   /* ERRATA-01: SPI SCK rate in Hz (0 = unchecked) */
    bool errata_check_spi_clk;         /* ERRATA-01: corrupt SPI reads when spi_hz > 0.85 * sysclk / 2 */
    uint32_t errata_spi_clk_violations;
    bool errata_require_safe_cfg;      /* ERRATA-02: flag plain WRITE to IOCON/NBTCFG/DBTCFG */
    uint32_t errata_unsafe_cfg_writes;
    bool errata_ram_ecc;               /* ERRATA-03: flag ECC DED on uninitialised RAM read when ECCEN=1 */
    bool errata_inject_ecc_ded;        /* ERRATA-03: inject one ECC DED error on next RAM read */
    uint8_t ram_init_mask[MCP_RAM_SIZE / 32]; /* 1 bit per 32-bit RAM word */
    uint16_t errata_osc_delay_reads;   /* ERRATA-04: OSCRDY stays 0 for this many MCP_OSC reads after reset */
    uint16_t osc_delay_rem;
    bool errata_check_fifo_byte1;      /* ERRATA-05: flag multi-byte writes setting UINC/TXREQ outside config */
    uint32_t errata_fifo_wide_writes;
    uint32_t ram_used;                 /* ERRATA-08: bytes allocated in Message RAM */
    /* statistics */
    uint32_t spi_transactions;
    uint32_t rx_dropped;
} mcp_emu_t;

void mcp_emu_init(mcp_emu_t *e, vbus_t *bus, const char *name, uint32_t sysclk);
void mcp_emu_set_pin_cb(mcp_emu_t *e, mcp_emu_pin_fn fn, void *ctx);
void mcp_emu_set_time(mcp_emu_t *e, uint64_t now);
/* SPI transaction (CS asserted for the duration). */
int mcp_emu_spi(mcp_emu_t *e, const uint8_t *tx, uint8_t *rx, size_t n);
/* Internal loopback handling and bus-off recovery; call after time advances. */
void mcp_emu_service(mcp_emu_t *e);
uint8_t mcp_emu_opmode(const mcp_emu_t *e);
bool mcp_emu_pin(const mcp_emu_t *e, int pin);
