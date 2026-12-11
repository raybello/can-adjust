# MCP2518FD Silicon Errata & Workaround Traceability

This document tracks the Microchip MCP2518FD / MCP2517FD silicon errata and hardware constraints (Microchip **DS80000789** / **DS20006027**) relevant to `can-adjust_fw`, the firmware workarounds implemented in `components/ca_core/src/mcp2518fd.c` and `main/Kconfig.projbuild`, how each erratum is modeled in the register-level emulator (`components/ca_core/src/mcp2518fd_emu.c`), and the dedicated host unit test ID in `test/host/test_mcp2518fd.c`.

## Summary Matrix

| Test ID | Silicon Erratum / Constraint | Firmware Workaround | Emulator Hook | Host Test (`test/host/test_mcp2518fd.c`) |
|---|---|---|---|---|
| **ERRATA-01** | SPI SCK > 0.85 × SYSCLK/2 causes sporadic SPI bit errors | `CONFIG_CA_SPI_HZ = 17000000` (≤ 17 MHz at 40 MHz crystal); `mcp_max_spi_hz()` helper | `spi_hz` + `errata_check_spi_clk` | `test_errata_01_spi_clock_limit` |
| **ERRATA-02** | Corrupted plain SPI reads/writes under bus/SPI load | `mcp_write_safe32()` for `IOCON`, `C1NBTCFG`, `C1DBTCFG`; `mcp_read_crc()` / `mcp_write_crc()`; `SPICRCIF` counted & cleared in `mcp_poll_status()` | `errata_require_safe_cfg`, `fault_corrupt_next_read`, CRC/format checks | `test_errata_02_crc_protected_config_and_write_crc` |
| **ERRATA-03** | Spurious Message RAM ECC errors (`SECIF`/`DEDIF`) on uninitialized RAM | `ram_init()` zeroes all 2048 B of Message RAM in 64 B word-aligned writes *before* enabling `ECCCON.ECCEN`; `mcp_poll_status()` tracks & clears `ECCIF`/`ECCSTAT` | `errata_ram_ecc`, `ram_init_mask`, `errata_inject_ecc_ded` | `test_errata_03_ram_ecc_init_and_ded_fault` |
| **ERRATA-04** | Oscillator stabilization delay (`OSC.OSCRDY = 0`) after `RESET` | `mcp_init()` polls `MCP_OSC` until `MCP_OSC_OSCRDY` is set (up to 100 polls) before reading `C1CON`/`DEVID` or entering configuration; returns `CA_ERR_IO` on timeout | `errata_osc_delay_reads` | `test_errata_04_osc_startup_oscrdy_delay` |
| **ERRATA-05** | Multi-byte RMW to `C1FIFOCON`/`C1TXQCON`/`C1TEFCON` races with hardware `UINC`/`TXREQ` | `mcp_rx()`, `mcp_tx()`, and `mcp_tef()` issue single-byte writes to byte 1 (`+1`) for `UINC` and `UINC\|TXREQ` | `errata_check_fifo_byte1` | `test_errata_05_fifo_single_byte_uinc_txreq` |
| **ERRATA-06** | Sticky `RXOVIF` in `C1FIFOSTA` / `C1TEFSTA` causes latched interrupt storm until explicitly cleared | `mcp_rx()` (and `mcp_tef()`) detects `MCP_STA_RXOVIF`, increments `rx_overflows`, clears only bit 3 via byte-0 write, and continues draining valid queued frames | `C1FIFOSTA.RXOVIF` sticky latch & `C1INT.RXOVIF` summary | `test_errata_06_rx_overflow_sticky_clear_and_drain` |
| **ERRATA-07** | TX abort (`ABAT`) and FIFO reset (`FRESET`) can desynchronize pending TX tracking / TEF | `mcp_abort_tx()` writes `ABAT` with current `opmode` to `C1CON+3` and clears `tx_pending_used`; `mcp_tef()` reconstructs headers safely if `seq` was cleared | `ABAT` clears `txreq`/FIFO + sets `TXABT`; `FRESET` resets FIFO pointers | `test_errata_07_tx_abort_and_fifo_reset_coherence` |
| **ERRATA-08** | Silicon allocates all 31 FIFOs (unused FIFOs consume 16 B each = 480 B) | `mcp_configure()` sizes TEF + TXQ + RX FIFO to stay ≤ 2048 B including the 480 B reserved by unused FIFOs (1520 B classic, 1996 B FD) | `allocate()` tracks `ram_used` across all 31 FIFOs and blocks exit from Config on overflow | `test_errata_08_ram_allocation_all_31_fifos` |

---

## Detailed Notes

### ERRATA-01 — SPI Clock Frequency Limit (`SCK ≤ 0.85 × SYSCLK/2`)
- **Silicon behavior**: On MCP2517FD/MCP2518FD, SPI transactions clocked above `0.85 × (SYSCLK / 2)` (17 MHz for a 40 MHz crystal) can suffer silent bit slips on MISO/MOSI due to internal clock-domain synchronization margins.
- **Workaround**: `main/Kconfig.projbuild` sets `CONFIG_CA_SPI_HZ = 17000000`. `mcp_max_spi_hz(sysclk_hz)` computes `(sysclk_hz * 85) / 200` for runtime/test verification.
- **Verification**: `test_errata_01_spi_clock_limit` sets `emu.errata_check_spi_clk = true` and verifies zero violations at 17 MHz and CRC error detection (`CA_ERR_CRC`) at 20 MHz.

### ERRATA-02 — CRC-Protected Configuration Writes (`READ_CRC`, `WRITE_CRC`, `WRITE_SAFE`)
- **Silicon behavior**: Unprotected SPI `READ`/`WRITE` transactions can return or latch corrupted words under electrical noise or marginal SPI timing.
- **Workaround**: `mcp_configure()` writes `MCP_IOCON`, `MCP_C1NBTCFG`, and `MCP_C1DBTCFG` with `mcp_write_safe32()` (`MCP_INS_WRITE_SAFE`), which the controller discards if CRC-16 mismatches. The driver also provides `mcp_read_crc()` (`MCP_INS_READ_CRC`) and `mcp_write_crc()` (`MCP_INS_WRITE_CRC`, enforcing 4-byte alignment for RAM accesses), and `mcp_poll_status()` counts and clears `MCP_INT_SPICRCIF` (`MCP_CRC` byte 2).
- **Verification**: `test_errata_02_crc_protected_config_and_write_crc` enables `emu.errata_require_safe_cfg = true`, runs `mcp_configure()`, asserts zero unsafe config writes, tests `WRITE_CRC`/`READ_CRC` round-trips and alignment rejection, and verifies `SPICRCIF` accounting and clearing.

### ERRATA-03 — Message RAM ECC Initialization & Double-Bit Error Handling
- **Silicon behavior**: Message RAM is uninitialized after power-on or `RESET`. Enabling `ECCCON.ECCEN` before initializing all 2048 bytes with 32-bit-aligned writes causes spurious `SECIF`/`DEDIF` faults when unused or partially written objects are read.
- **Workaround**: `ram_init()` in `mcp2518fd.c` writes zeroes across the full 2048-byte RAM (`0x400..0xBFF`) in 64-byte word-aligned blocks before writing `MCP_ECCCON_ECCEN`. `mcp_poll_status()` checks `MCP_INT_ECCIF`, increments `stats.sys_errors`, and clears `SECIF`/`DEDIF` in `MCP_ECCSTAT`.
- **Verification**: `test_errata_03_ram_ecc_init_and_ded_fault` enables `emu.errata_ram_ecc = true`, verifies that reading uninitialized RAM with ECC enabled triggers `DEDIF`/`ECCIF`, verifies that `mcp_configure()` initializes all 2048 bytes cleanly with zero ECC errors, and verifies injected DED fault detection and clearing.

### ERRATA-04 — Oscillator Startup (`OSC.OSCRDY`) Delay After Reset
- **Silicon behavior**: Following `MCP_INS_RESET`, the crystal oscillator and internal clock tree require stabilization time during which `OSC.OSCRDY` reads `0`. Accessing controller registers or leaving Configuration mode prematurely fails or leaves the controller misconfigured.
- **Workaround**: `mcp_init()` polls `MCP_OSC` up to 100 times waiting for `MCP_OSC_OSCRDY` before reading `C1CON` and `DEVID`. If `OSCRDY` does not assert, `mcp_init()` returns `CA_ERR_IO` with `m->ready = false`.
- **Verification**: `test_errata_04_osc_startup_oscrdy_delay` configures `emu.errata_osc_delay_reads = 5` (verifying poll-and-succeed) and `150` (verifying clean `CA_ERR_IO` failure).

### ERRATA-05 — Single-Byte `UINC` / `TXREQ` Writes to FIFO Control Registers
- **Silicon behavior**: Performing a 32-bit write to `C1FIFOCON`/`C1TXQCON`/`C1TEFCON` to set `UINC` or `TXREQ` outside Configuration mode can race with hardware status/control updates or accidentally assert `FRESET`.
- **Workaround**: `mcp_rx()`, `mcp_tx()`, and `mcp_tef()` issue 1-byte SPI writes to register offset `+1` (`MCP_C1FIFOCON(n) + 1`, `MCP_C1TXQCON + 1`, `MCP_C1TEFCON + 1`).
- **Verification**: `test_errata_05_fifo_single_byte_uinc_txreq` enables `emu.errata_check_fifo_byte1 = true`, exercises TX/RX/TEF, asserts `errata_fifo_wide_writes == 0`, and confirms a synthetic 32-bit write is caught by the emulator.

### ERRATA-06 — Sticky RX FIFO Overflow (`RXOVIF`) & Coherent Drain
- **Silicon behavior**: `C1FIFOSTA.RXOVIF` is sticky and propagates to `C1INT.RXOVIF`. It must be cleared by writing `0` to bit 3 of byte 0 of `C1FIFOSTA`; unread frames already stored in the FIFO remain valid and must be drained in order via `UINC`.
- **Workaround**: `mcp_rx()` checks `MCP_STA_RXOVIF`, increments `m->stats.rx_overflows`, writes `(uint8_t)(sta & ~MCP_STA_RXOVIF)` to byte 0 of `MCP_C1FIFOSTA(RX_FIFO)`, and proceeds to read and `UINC` the oldest valid frame.
- **Verification**: `test_errata_06_rx_overflow_sticky_clear_and_drain` overflows the 32-deep RX FIFO with 38 frames, confirms `C1INT.RXOVIF` is latched, confirms the first `mcp_rx()` clears `RXOVIF` and returns frame 0, confirms all 32 buffered frames drain in exact FIFO order, and confirms normal reception resumes afterward.

### ERRATA-07 — TX Abort (`ABAT`) & FIFO Reset (`FRESET`) Coherence
- **Silicon behavior**: Aborting queued transmissions via `C1CON.ABAT` or resetting a FIFO via `FRESET` clears hardware queues and sets `TXABT`, which can desynchronize host-side TX sequence tracking if not cleared in lockstep.
- **Workaround**: `mcp_abort_tx()` writes `ABAT` while preserving `REQOP = m->opmode` to `C1CON+3` and clears `m->tx_pending_used`. `mcp_tef()` falls back to reconstructing the frame header from the TEF object if a sequence slot was cleared.
- **Verification**: `test_errata_07_tx_abort_and_fifo_reset_coherence` queues frames, aborts them with `mcp_abort_tx()`, verifies zero frames reach the bus and `TXABT` is set, verifies subsequent TX + TEF echo works cleanly, and verifies `FRESET` on the RX FIFO discards stale frames without breaking subsequent reception.

### ERRATA-08 — Message RAM Allocation Across All 31 FIFOs
- **Silicon behavior**: The MCP2518FD hardware allocates RAM for all 31 FIFOs even if only FIFO 1 is enabled; unused FIFOs retain their reset size of 1 × (8 B header + 8 B payload) = 16 B each (480 B total for FIFOs 2..31).
- **Workaround**: `mcp_configure()` explicitly budgets the 480 B overhead:
  - **CAN 2.0**: TEF `12 × 12` (144 B) + TXQ `16 × 16` (256 B) + RX `32 × 20` (640 B) + unused FIFOs (480 B) = **1520 B** ≤ 2048 B.
  - **CAN FD**: TEF `8 × 12` (96 B) + TXQ `6 × 72` (432 B) + RX `13 × 76` (988 B) + unused FIFOs (480 B) = **1996 B** ≤ 2048 B.
- **Verification**: `test_errata_08_ram_allocation_all_31_fifos` verifies `emu.ram_used == 1520` (classic) and `1996` (FD), both `<= 2048` with `ram_overflow == false`.
