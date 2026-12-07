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
