/* MCP2518FD driver <-> register-level emulator tests, plus emulator conformance. */
#include "ca/mcp2518fd.h"
#include "ca/mcp2518fd_emu.h"
#include "support.h"

static vbus_t bus;
static mcp_emu_t emu[3];
static mcp_t drv[3];
static int pin_events[3][2];

static int spi(void *ctx, const uint8_t *tx, uint8_t *rx, size_t n) {
    mcp_emu_t *e = ctx;
    mcp_emu_set_time(e, g_test_now);
    return mcp_emu_spi(e, tx, rx, n);
}

static void pin_cb(void *ctx, int pin, bool lvl) {
    int i = (int)(intptr_t)ctx;
    if (lvl) pin_events[i][pin]++;
}

static void advance(uint64_t us) {
    uint64_t end = g_test_now + us;
    while (g_test_now < end) {
        g_test_now += 20;
        for (int i = 0; i < 3; i++) mcp_emu_set_time(&emu[i], g_test_now);
        vbus_advance(&bus, g_test_now);
        for (int i = 0; i < 3; i++) mcp_emu_service(&emu[i]);
    }
}

void setUp(void) {
    test_clock_install(1000000);
    vbus_init(&bus);
    memset(pin_events, 0, sizeof pin_events);
    for (int i = 0; i < 3; i++) {
        mcp_emu_init(&emu[i], &bus, i == 0 ? "A" : i == 1 ? "B" : "C", 40000000);
        mcp_emu_set_pin_cb(&emu[i], pin_cb, (void *)(intptr_t)i);
        mcp_spi_t s = {spi, &emu[i]};
        TEST_ASSERT_EQUAL(CA_OK, mcp_init(&drv[i], &s, (uint8_t)i));
    }
}

void tearDown(void) { test_clock_uninstall(); }

static void configure(int i, uint32_t nbps, uint32_t dbps, bool fd, mcp_op_t op) {
    mcp_cfg_t c = {.sysclk_hz = 40000000, .nominal_bps = nbps, .data_bps = dbps, .fd = fd, .op = op};
    TEST_ASSERT_EQUAL(CA_OK, mcp_configure(&drv[i], &c));
}

static ca_frame_t mk(uint32_t id, bool ext, uint8_t len, bool fd, bool brs) {
    ca_frame_t f = {0};
    f.id = id;
    f.len = len;
    if (ext) f.flags |= CA_F_EXT;
    if (fd) f.flags |= CA_F_FDF;
    if (brs) f.flags |= CA_F_BRS;
    for (int i = 0; i < len; i++) f.data[i] = (uint8_t)(i * 7 + id);
    return f;
}

/* ---------------------------------------------------------------- tests */
static void test_reset_values(void) {
    uint32_t v;
    mcp_read32(&drv[0], MCP_C1CON, &v);
    TEST_ASSERT_EQUAL_HEX32(MCP_CON_RESET, v);
    mcp_read32(&drv[0], MCP_C1NBTCFG, &v);
    TEST_ASSERT_EQUAL_HEX32(0x003E0F0F, v);
    mcp_read32(&drv[0], MCP_C1DBTCFG, &v);
    TEST_ASSERT_EQUAL_HEX32(0x000E0303, v);
    mcp_read32(&drv[0], MCP_OSC, &v);
    TEST_ASSERT_TRUE(v & MCP_OSC_OSCRDY);
    mcp_read32(&drv[0], MCP_IOCON, &v);
    TEST_ASSERT_EQUAL_HEX32(0x03000003, v);
    TEST_ASSERT_EQUAL_HEX32(0x10, drv[0].devid);
}

static void test_bittiming(void) {
    mcp_bt_t bt;
    TEST_ASSERT_EQUAL(CA_OK, mcp_bittiming_calc(40000000, 500000, 800, false, &bt));
    TEST_ASSERT_EQUAL(1, bt.brp);
    TEST_ASSERT_EQUAL(63, bt.tseg1);
    TEST_ASSERT_EQUAL(16, bt.tseg2);
    TEST_ASSERT_EQUAL(CA_OK, mcp_bittiming_calc(40000000, 2000000, 800, true, &bt));
    TEST_ASSERT_EQUAL(1, bt.brp);
    TEST_ASSERT_EQUAL(15, bt.tseg1);
    TEST_ASSERT_EQUAL(4, bt.tseg2);
    TEST_ASSERT_EQUAL(CA_OK, mcp_bittiming_calc(40000000, 125000, 875, false, &bt));
    TEST_ASSERT_EQUAL(40000000u, bt.brp * 125000u * (1u + bt.tseg1 + bt.tseg2));
    TEST_ASSERT_EQUAL(CA_OK, mcp_bittiming_calc(40000000, 5000000, 750, true, &bt));
    TEST_ASSERT_EQUAL(8, 1 + bt.tseg1 + bt.tseg2);
    TEST_ASSERT_NOT_EQUAL(CA_OK, mcp_bittiming_calc(40000000, 333333, 800, false, &bt));
}

static void test_classic_tx_rx_and_tef(void) {
    configure(0, 500000, 0, false, MCP_OP_NORMAL);
    configure(1, 500000, 0, false, MCP_OP_NORMAL);
    ca_frame_t f = mk(0x7E0, false, 8, false, false), r, echo;
    TEST_ASSERT_EQUAL(CA_OK, mcp_tx(&drv[0], &f));
    advance(1000);
    TEST_ASSERT_EQUAL(1, mcp_rx(&drv[1], &r));
    TEST_ASSERT_EQUAL_HEX32(0x7E0, r.id);
    TEST_ASSERT_EQUAL(8, r.len);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(f.data, r.data, 8);
    TEST_ASSERT_EQUAL(1, r.bus);
    TEST_ASSERT_TRUE(r.ts_us > 1000000 && r.ts_us <= g_test_now);
    TEST_ASSERT_EQUAL(0, mcp_rx(&drv[1], &r));
    TEST_ASSERT_EQUAL(1, mcp_tef(&drv[0], &echo));
    TEST_ASSERT_TRUE(echo.flags & CA_F_TX);
    TEST_ASSERT_EQUAL_HEX32(0x7E0, echo.id);
    TEST_ASSERT_EQUAL(0, mcp_tef(&drv[0], &echo));
    TEST_ASSERT_TRUE(pin_events[1][1] >= 1);   /* INT1 (RX) asserted on B */
    TEST_ASSERT_FALSE(mcp_emu_pin(&emu[1], 1)); /* and released after draining */
}

static void test_ext_and_fd(void) {
    configure(0, 500000, 2000000, true, MCP_OP_NORMAL);
    configure(1, 500000, 2000000, true, MCP_OP_NORMAL);
    ca_frame_t a = mk(0x18DAF110, true, 64, true, true), b = mk(0x123, false, 20, true, false), r;
    TEST_ASSERT_EQUAL(CA_OK, mcp_tx(&drv[0], &a));
    TEST_ASSERT_EQUAL(CA_OK, mcp_tx(&drv[0], &b));
    advance(2000);
    TEST_ASSERT_EQUAL(1, mcp_rx(&drv[1], &r));
    TEST_ASSERT_EQUAL_HEX32(0x18DAF110, r.id);
    TEST_ASSERT_TRUE(r.flags & CA_F_EXT);
    TEST_ASSERT_TRUE(r.flags & CA_F_FDF);
    TEST_ASSERT_TRUE(r.flags & CA_F_BRS);
    TEST_ASSERT_EQUAL(64, r.len);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(a.data, r.data, 64);
    TEST_ASSERT_EQUAL(1, mcp_rx(&drv[1], &r));
    TEST_ASSERT_EQUAL_HEX32(0x123, r.id);
    TEST_ASSERT_EQUAL(20, r.len); /* 20 is a valid FD length */
    TEST_ASSERT_EQUAL_UINT8_ARRAY(b.data, r.data, 20);
}

static void test_fd_len_rounding(void) {
    configure(0, 500000, 2000000, true, MCP_OP_NORMAL);
    configure(1, 500000, 2000000, true, MCP_OP_NORMAL);
    ca_frame_t a = mk(0x100, false, 13, true, true), r;
    TEST_ASSERT_EQUAL(CA_OK, mcp_tx(&drv[0], &a));
    advance(1000);
    TEST_ASSERT_EQUAL(1, mcp_rx(&drv[1], &r));
    TEST_ASSERT_EQUAL(16, r.len);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(a.data, r.data, 13);
    TEST_ASSERT_EQUAL_HEX8(0xCC, r.data[13]);
}

static void test_rate_mismatch_errors(void) {
    configure(0, 500000, 0, false, MCP_OP_NORMAL);
    configure(1, 250000, 0, false, MCP_OP_LISTEN_ONLY);
    configure(2, 500000, 0, false, MCP_OP_NORMAL); /* provides ACK */
    ca_frame_t f = mk(0x100, false, 8, false, false), r;
    for (int i = 0; i < 3; i++) TEST_ASSERT_EQUAL(CA_OK, mcp_tx(&drv[0], &f));
    advance(2000);
    TEST_ASSERT_EQUAL(0, mcp_rx(&drv[1], &r));
    mcp_poll_status(&drv[1]);
    TEST_ASSERT_TRUE(drv[1].stats.rec >= 3);
    TEST_ASSERT_TRUE(drv[1].stats.can_errors >= 1);
    TEST_ASSERT_EQUAL(1, mcp_rx(&drv[2], &r));
}

static void test_listen_only_no_ack_passive(void) {
    configure(0, 500000, 0, false, MCP_OP_NORMAL);
    configure(1, 500000, 0, false, MCP_OP_LISTEN_ONLY);
    ca_frame_t f = mk(0x200, false, 8, false, false), r;
    TEST_ASSERT_EQUAL(CA_OK, mcp_tx(&drv[0], &f));
    advance(20000);
    mcp_poll_status(&drv[0]);
    TEST_ASSERT_EQUAL(2, drv[0].stats.state); /* error passive, never bus-off */
    TEST_ASSERT_EQUAL(128, drv[0].stats.tec);
    TEST_ASSERT_EQUAL(1, mcp_rx(&drv[1], &r)); /* listen-only still sees the frame */
}

static void test_bit_errors_busoff_and_recovery(void) {
    configure(0, 500000, 0, false, MCP_OP_NORMAL);
    configure(1, 500000, 0, false, MCP_OP_NORMAL);
    bus.fault_error_permille = 1000;
    ca_frame_t f = mk(0x200, false, 8, false, false);
    TEST_ASSERT_EQUAL(CA_OK, mcp_tx(&drv[0], &f));
    bool seen_busoff = false;
    for (int i = 0; i < 100 && !seen_busoff; i++) {
        advance(200);
        mcp_poll_status(&drv[0]);
        seen_busoff = drv[0].stats.state == 3;
    }
    TEST_ASSERT_TRUE(seen_busoff);
    bus.fault_error_permille = 0;
    advance(5000); /* recovery after 128 x 11 recessive bits */
    mcp_poll_status(&drv[0]);
    TEST_ASSERT_NOT_EQUAL(3, drv[0].stats.state);
}

static void test_tx_rejected_in_listen_only(void) {
    configure(0, 500000, 0, false, MCP_OP_LISTEN_ONLY);
    ca_frame_t f = mk(0x200, false, 8, false, false);
    TEST_ASSERT_EQUAL(CA_ERR_STATE, mcp_tx(&drv[0], &f));
}

static void test_rx_overflow(void) {
    configure(0, 500000, 0, false, MCP_OP_NORMAL);
    configure(1, 500000, 0, false, MCP_OP_NORMAL);
    ca_frame_t f = mk(0x300, false, 8, false, false), r;
    for (int i = 0; i < 40; i++) {
        while (mcp_tx(&drv[0], &f) == CA_ERR_AGAIN) advance(200);
        advance(250);
    }
    advance(5000);
    int got = 0;
    while (mcp_rx(&drv[1], &r) == 1) got++;
    TEST_ASSERT_EQUAL(32, got);
    TEST_ASSERT_TRUE(drv[1].stats.rx_overflows >= 1);
}

static void test_txq_full(void) {
    configure(0, 500000, 0, false, MCP_OP_NORMAL);
    ca_frame_t f = mk(0x300, false, 8, false, false);
    int ok = 0;
    for (int i = 0; i < 40; i++)
        if (mcp_tx(&drv[0], &f) == CA_OK) ok++;
    TEST_ASSERT_EQUAL(16, ok);
}

static void test_internal_loopback(void) {
    configure(0, 500000, 0, false, MCP_OP_INT_LOOPBACK);
    ca_frame_t f = mk(0x42, false, 3, false, false), r;
    /* TX in loopback is allowed by the driver */
    TEST_ASSERT_EQUAL(CA_OK, mcp_tx(&drv[0], &f));
    TEST_ASSERT_EQUAL(1, mcp_rx(&drv[0], &r));
    TEST_ASSERT_EQUAL_HEX32(0x42, r.id);
    TEST_ASSERT_EQUAL(0, mcp_rx(&drv[1], &r)); /* nothing on the bus */
}

static void test_read_crc_and_corruption(void) {
    uint8_t b[4];
    TEST_ASSERT_EQUAL(CA_OK, mcp_read_crc(&drv[0], MCP_C1CON, b, 4));
    TEST_ASSERT_EQUAL_HEX32(MCP_CON_RESET, ca_rd_u32le(b));
    emu[0].fault_corrupt_next_read = true;
    TEST_ASSERT_EQUAL(CA_ERR_CRC, mcp_read_crc(&drv[0], MCP_C1CON, b, 4));
    TEST_ASSERT_EQUAL(1, drv[0].stats.spi_crc_errors);
}

static void test_write_safe_bad_crc_ignored(void) {
    uint8_t tx[8] = {(MCP_INS_WRITE_SAFE << 4) | 0, MCP_C1NBTCFG, 1, 2, 3, 4, 0, 0}, rx[8];
    mcp_emu_spi(&emu[0], tx, rx, 8);
    uint32_t v;
    mcp_read32(&drv[0], MCP_C1NBTCFG, &v);
    TEST_ASSERT_EQUAL_HEX32(0x003E0F0F, v);
    mcp_read32(&drv[0], MCP_CRC, &v);
    TEST_ASSERT_TRUE(v & MCP_CRC_CRCERRIF);
}

static void test_config_regs_locked_outside_config(void) {
    configure(0, 500000, 0, false, MCP_OP_NORMAL);
    uint32_t before, after;
    mcp_read32(&drv[0], MCP_C1NBTCFG, &before);
    mcp_write32(&drv[0], MCP_C1NBTCFG, 0x01020304);
    mcp_read32(&drv[0], MCP_C1NBTCFG, &after);
    TEST_ASSERT_EQUAL_HEX32(before, after);
}

static void test_ram_overflow_refused(void) {
    /* RX FIFO1: 32 x (12 + 64) bytes = 2432 > 2048 -> must stay in configuration */
    mcp_write32(&drv[0], MCP_C1FIFOCON(1), (7u << MCP_FIFO_PLSIZE_SHIFT) | (31u << MCP_FIFO_FSIZE_SHIFT) | MCP_FIFO_RXTSEN);
    uint8_t req = MCP_MODE_NORMAL_FD;
    mcp_write(&drv[0], MCP_C1CON + 3, &req, 1);
    uint8_t mode;
    mcp_get_opmode(&drv[0], &mode);
    TEST_ASSERT_EQUAL(MCP_MODE_CONFIG, mode);
}

static void test_filter_ext_only(void) {
    configure(0, 500000, 0, false, MCP_OP_NORMAL);
    configure(1, 500000, 0, false, MCP_OP_NORMAL);
    /* B: replace accept-all with "29-bit only" filter: EXIDE=1, MIDE=1 */
    uint8_t req = MCP_MODE_CONFIG;
    mcp_write(&drv[1], MCP_C1CON + 3, &req, 1);
    uint8_t fc = 0;
    mcp_write(&drv[1], MCP_C1FLTCON(0), &fc, 1);
    mcp_write32(&drv[1], MCP_C1FLTOBJ(0), MCP_FLTOBJ_EXIDE);
    mcp_write32(&drv[1], MCP_C1MASK(0), MCP_MASK_MIDE);
    fc = MCP_FLT_EN | 1;
    mcp_write(&drv[1], MCP_C1FLTCON(0), &fc, 1);
    mcp_set_op(&drv[1], MCP_OP_NORMAL);
    ca_frame_t s = mk(0x100, false, 8, false, false), x = mk(0x18DB33F1, true, 8, false, false), r;
    mcp_tx(&drv[0], &s);
    mcp_tx(&drv[0], &x);
    advance(2000);
    TEST_ASSERT_EQUAL(1, mcp_rx(&drv[1], &r));
    TEST_ASSERT_EQUAL_HEX32(0x18DB33F1, r.id);
    TEST_ASSERT_EQUAL(0, mcp_rx(&drv[1], &r));
}

static void test_arbitration_order(void) {
    configure(0, 500000, 0, false, MCP_OP_NORMAL);
    configure(1, 500000, 0, false, MCP_OP_NORMAL);
    configure(2, 500000, 0, false, MCP_OP_NORMAL);
    ca_frame_t hi = mk(0x100, false, 8, false, false), lo = mk(0x700, false, 8, false, false), r;
    mcp_tx(&drv[0], &lo);
    mcp_tx(&drv[1], &hi);
    advance(2000);
    TEST_ASSERT_EQUAL(1, mcp_rx(&drv[2], &r));
    TEST_ASSERT_EQUAL_HEX32(0x100, r.id);
    TEST_ASSERT_EQUAL(1, mcp_rx(&drv[2], &r));
    TEST_ASSERT_EQUAL_HEX32(0x700, r.id);
}

static void test_timestamps_monotonic(void) {
    configure(0, 500000, 0, false, MCP_OP_NORMAL);
    configure(1, 500000, 0, false, MCP_OP_NORMAL);
    ca_frame_t f = mk(0x10, false, 8, false, false), r;
    uint64_t last = 0;
    for (int i = 0; i < 10; i++) {
        mcp_tx(&drv[0], &f);
        advance(500);
        TEST_ASSERT_EQUAL(1, mcp_rx(&drv[1], &r));
        TEST_ASSERT_TRUE(r.ts_us > last);
        TEST_ASSERT_TRUE(r.ts_us <= g_test_now);
        TEST_ASSERT_TRUE(g_test_now - r.ts_us < 600);
        last = r.ts_us;
    }
}

/* --------------------------------------------------------- errata tests */

/* ERRATA-01: SPI SCK must not exceed 0.85 * SYSCLK/2 (17 MHz @ 40 MHz SYSCLK). */
static void test_errata_01_spi_clock_limit(void) {
    TEST_ASSERT_EQUAL_UINT32(17000000u, mcp_max_spi_hz(40000000u));
    TEST_ASSERT_EQUAL_UINT32(8500000u, mcp_max_spi_hz(20000000u));
    emu[0].errata_check_spi_clk = true;
    /* Within limit: READ_CRC succeeds with zero violations */
    emu[0].spi_hz = mcp_max_spi_hz(40000000u);
    uint8_t buf[4];
    TEST_ASSERT_EQUAL(CA_OK, mcp_read_crc(&drv[0], MCP_C1CON, buf, 4));
    TEST_ASSERT_EQUAL_UINT32(0, emu[0].errata_spi_clk_violations);
    /* Exceeding limit (20 MHz > 17 MHz): emulator models bit-slip -> CA_ERR_CRC */
    emu[0].spi_hz = 20000000u;
    TEST_ASSERT_EQUAL(CA_ERR_CRC, mcp_read_crc(&drv[0], MCP_C1CON, buf, 4));
    TEST_ASSERT_EQUAL_UINT32(1, emu[0].errata_spi_clk_violations);
    TEST_ASSERT_EQUAL_UINT32(1, drv[0].stats.spi_crc_errors);
}

/* ERRATA-02: CRC-protected config writes (WRITE_SAFE / WRITE_CRC / READ_CRC). */
static void test_errata_02_crc_protected_config_and_write_crc(void) {
    emu[0].errata_require_safe_cfg = true;
    configure(0, 500000, 2000000, true, MCP_OP_NORMAL);
    /* Driver must configure IOCON, C1NBTCFG, C1DBTCFG via WRITE_SAFE only */
    TEST_ASSERT_EQUAL_UINT32(0, emu[0].errata_unsafe_cfg_writes);

    /* Direct WRITE_CRC to RAM (word-aligned) + READ_CRC round-trip */
    uint8_t wr[8] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88};
    uint8_t rd[8] = {0};
    TEST_ASSERT_EQUAL(CA_OK, mcp_write_crc(&drv[0], MCP_RAM_START + 0x700, wr, 8));
    TEST_ASSERT_EQUAL(CA_OK, mcp_read_crc(&drv[0], MCP_RAM_START + 0x700, rd, 8));
    TEST_ASSERT_EQUAL_UINT8_ARRAY(wr, rd, 8);
    /* Non-word-aligned RAM length rejected by driver */
    TEST_ASSERT_EQUAL(CA_ERR_INVALID, mcp_write_crc(&drv[0], MCP_RAM_START + 0x700, wr, 3));

    /* Corrupted WRITE_CRC sets SPICRCIF, which mcp_poll_status() counts & clears */
    uint8_t bad[10] = {(MCP_INS_WRITE_CRC << 4) | 0x4, 0x00, 1, 0xAA, 0xBB, 0xCC, 0xDD, 0x00, 0x00};
    uint8_t dummy[10];
    mcp_emu_spi(&emu[0], bad, dummy, 9);
    uint32_t before_crc_err = drv[0].stats.spi_crc_errors;
    TEST_ASSERT_EQUAL(CA_OK, mcp_poll_status(&drv[0]));
    TEST_ASSERT_EQUAL_UINT32(before_crc_err + 1, drv[0].stats.spi_crc_errors);
    uint32_t crc_reg = 0;
    TEST_ASSERT_EQUAL(CA_OK, mcp_read32(&drv[0], MCP_CRC, &crc_reg));
    TEST_ASSERT_EQUAL_HEX32(0, crc_reg & (MCP_CRC_CRCERRIF | MCP_CRC_FERRIF));
}

/* ERRATA-03: Message RAM must be zero-initialized before enabling ECC; ECC DED handling. */
static void test_errata_03_ram_ecc_init_and_ded_fault(void) {
    emu[0].errata_ram_ecc = true;
    /* Uninitialized RAM read with ECC enabled triggers ECCIF + DEDIF */
    TEST_ASSERT_EQUAL(CA_OK, mcp_write32(&drv[0], MCP_ECCCON, MCP_ECCCON_ECCEN));
    uint8_t tmp[4];
    TEST_ASSERT_EQUAL(CA_OK, mcp_read(&drv[0], MCP_RAM_START, tmp, 4));
    uint32_t eccstat = 0;
    TEST_ASSERT_EQUAL(CA_OK, mcp_read32(&drv[0], MCP_ECCSTAT, &eccstat));
    TEST_ASSERT_TRUE(eccstat & MCP_ECCSTAT_DEDIF);
    /* mcp_poll_status() counts and clears ECCIF/ECCSTAT */
    TEST_ASSERT_EQUAL(CA_OK, mcp_poll_status(&drv[0]));
    TEST_ASSERT_TRUE(drv[0].stats.sys_errors >= 1);
    TEST_ASSERT_EQUAL(CA_OK, mcp_read32(&drv[0], MCP_ECCSTAT, &eccstat));
    TEST_ASSERT_EQUAL_HEX32(0, eccstat & (MCP_ECCSTAT_SECIF | MCP_ECCSTAT_DEDIF));

    /* Driver's mcp_configure() runs ram_init() before enabling ECC: zero ECC faults across all 2 KB */
    TEST_ASSERT_EQUAL(CA_OK, mcp_reset(&drv[0]));
    configure(0, 500000, 0, false, MCP_OP_NORMAL);
    uint32_t sys_before = drv[0].stats.sys_errors;
    for (uint16_t off = 0; off < MCP_RAM_SIZE; off += 64) {
        uint8_t blk[64];
        TEST_ASSERT_EQUAL(CA_OK, mcp_read(&drv[0], (uint16_t)(MCP_RAM_START + off), blk, sizeof blk));
    }
    TEST_ASSERT_EQUAL(CA_OK, mcp_poll_status(&drv[0]));
    TEST_ASSERT_EQUAL_UINT32(sys_before, drv[0].stats.sys_errors);

    /* Injected DED fault on a subsequent RAM read is reported & cleared */
    emu[0].errata_inject_ecc_ded = true;
    TEST_ASSERT_EQUAL(CA_OK, mcp_read(&drv[0], MCP_RAM_START + 16, tmp, 4));
    TEST_ASSERT_EQUAL(CA_OK, mcp_poll_status(&drv[0]));
    TEST_ASSERT_EQUAL_UINT32(sys_before + 1, drv[0].stats.sys_errors);
}

/* ERRATA-04: OSC.OSCRDY startup delay after RESET. */
static void test_errata_04_osc_startup_oscrdy_delay(void) {
    mcp_spi_t s = {spi, &emu[0]};
    /* 5 reads before OSCRDY asserts: mcp_init() polls and succeeds */
    emu[0].errata_osc_delay_reads = 5;
    TEST_ASSERT_EQUAL(CA_OK, mcp_init(&drv[0], &s, 0));
    TEST_ASSERT_TRUE(drv[0].ready);
    TEST_ASSERT_EQUAL(MCP_MODE_CONFIG, drv[0].opmode);

    /* Stuck oscillator (>100 polls): mcp_init() fails cleanly with CA_ERR_IO */
    emu[0].errata_osc_delay_reads = 150;
    TEST_ASSERT_EQUAL(CA_ERR_IO, mcp_init(&drv[0], &s, 0));
    TEST_ASSERT_FALSE(drv[0].ready);
    emu[0].errata_osc_delay_reads = 0;
}

/* ERRATA-05: Single-byte writes to byte 1 for UINC/TXREQ outside Config mode. */
static void test_errata_05_fifo_single_byte_uinc_txreq(void) {
    emu[0].errata_check_fifo_byte1 = true;
    emu[1].errata_check_fifo_byte1 = true;
    configure(0, 500000, 0, false, MCP_OP_NORMAL);
    configure(1, 500000, 0, false, MCP_OP_NORMAL);

    ca_frame_t f = mk(0x321, false, 8, false, false), r, echo;
    TEST_ASSERT_EQUAL(CA_OK, mcp_tx(&drv[0], &f));
    advance(1000);
    TEST_ASSERT_EQUAL(1, mcp_rx(&drv[1], &r));
    TEST_ASSERT_EQUAL(1, mcp_tef(&drv[0], &echo));
    TEST_ASSERT_EQUAL_UINT32(0, emu[0].errata_fifo_wide_writes);
    TEST_ASSERT_EQUAL_UINT32(0, emu[1].errata_fifo_wide_writes);

    /* Confirm emulator catches a wide 32-bit write setting UINC */
    TEST_ASSERT_EQUAL(CA_OK, mcp_write32(&drv[0], MCP_C1TXQCON, MCP_FIFO_UINC | MCP_FIFO_TXREQ));
    TEST_ASSERT_EQUAL_UINT32(1, emu[0].errata_fifo_wide_writes);
}

/* ERRATA-06: RX FIFO overflow sticky RXOVIF clear and coherent drain recovery. */
static void test_errata_06_rx_overflow_sticky_clear_and_drain(void) {
    configure(0, 500000, 0, false, MCP_OP_NORMAL);
    configure(1, 500000, 0, false, MCP_OP_NORMAL);
    /* Fill 32-deep RX FIFO + trigger overflow with 6 extra frames */
    for (int i = 0; i < 38; i++) {
        ca_frame_t f = mk((uint32_t)(0x400 + i), false, 8, false, false);
        while (mcp_tx(&drv[0], &f) == CA_ERR_AGAIN) advance(200);
        advance(250);
    }
    advance(5000);
    /* C1INT.RXOVIF must be latched before drain */
    uint32_t inten = 0;
    TEST_ASSERT_EQUAL(CA_OK, mcp_read32(&drv[1], MCP_C1INT, &inten));
    TEST_ASSERT_TRUE(inten & MCP_INT_RXOVIF);

    /* First mcp_rx() clears sticky RXOVIF and returns oldest valid frame (0x400) */
    ca_frame_t r;
    TEST_ASSERT_EQUAL(1, mcp_rx(&drv[1], &r));
    TEST_ASSERT_EQUAL_HEX32(0x400, r.id);
    TEST_ASSERT_EQUAL_UINT32(1, drv[1].stats.rx_overflows);
    TEST_ASSERT_EQUAL(CA_OK, mcp_read32(&drv[1], MCP_C1INT, &inten));
    TEST_ASSERT_FALSE(inten & MCP_INT_RXOVIF);

    /* Remaining 31 valid frames drain in exact FIFO order */
    for (int i = 1; i < 32; i++) {
        TEST_ASSERT_EQUAL(1, mcp_rx(&drv[1], &r));
        TEST_ASSERT_EQUAL_HEX32((uint32_t)(0x400 + i), r.id);
    }
    TEST_ASSERT_EQUAL(0, mcp_rx(&drv[1], &r));

    /* Post-recovery reception works cleanly */
    ca_frame_t post = mk(0x555, false, 4, false, false);
    TEST_ASSERT_EQUAL(CA_OK, mcp_tx(&drv[0], &post));
    advance(1000);
    TEST_ASSERT_EQUAL(1, mcp_rx(&drv[1], &r));
    TEST_ASSERT_EQUAL_HEX32(0x555, r.id);
}

/* ERRATA-07: TX abort (ABAT) & FIFO reset (FRESET) pending-queue / TEF coherence. */
static void test_errata_07_tx_abort_and_fifo_reset_coherence(void) {
    configure(0, 500000, 0, false, MCP_OP_NORMAL);
    configure(1, 500000, 0, false, MCP_OP_NORMAL);

    /* Queue 4 frames without advancing bus, then abort */
    for (int i = 0; i < 4; i++) {
        ca_frame_t f = mk((uint32_t)(0x600 + i), false, 8, false, false);
        TEST_ASSERT_EQUAL(CA_OK, mcp_tx(&drv[0], &f));
    }
    TEST_ASSERT_EQUAL(CA_OK, mcp_abort_tx(&drv[0]));
    advance(2000);
    /* No aborted frames should have reached the bus */
    ca_frame_t r, echo;
    TEST_ASSERT_EQUAL(0, mcp_rx(&drv[1], &r));
    uint32_t txqsta = 0;
    TEST_ASSERT_EQUAL(CA_OK, mcp_read32(&drv[0], MCP_C1TXQSTA, &txqsta));
    TEST_ASSERT_TRUE(txqsta & MCP_STA_TXABT);

    /* Subsequent TX + TEF echo works cleanly after abort */
    ca_frame_t okf = mk(0x610, false, 6, false, false);
    TEST_ASSERT_EQUAL(CA_OK, mcp_tx(&drv[0], &okf));
    advance(1000);
    TEST_ASSERT_EQUAL(1, mcp_rx(&drv[1], &r));
    TEST_ASSERT_EQUAL_HEX32(0x610, r.id);
    TEST_ASSERT_EQUAL(1, mcp_tef(&drv[0], &echo));
    TEST_ASSERT_EQUAL_HEX32(0x610, echo.id);
    TEST_ASSERT_TRUE(echo.flags & CA_F_TX);

    /* FRESET on RX FIFO discards unread frames cleanly without breaking next RX */
    ca_frame_t dropf = mk(0x620, false, 8, false, false);
    TEST_ASSERT_EQUAL(CA_OK, mcp_tx(&drv[0], &dropf));
    advance(1000);
    uint8_t freset = (uint8_t)(MCP_FIFO_FRESET >> 8);
    TEST_ASSERT_EQUAL(CA_OK, mcp_write(&drv[1], (uint16_t)(MCP_C1FIFOCON(1) + 1), &freset, 1));
    TEST_ASSERT_EQUAL(0, mcp_rx(&drv[1], &r));
    ca_frame_t after = mk(0x621, false, 8, false, false);
    TEST_ASSERT_EQUAL(CA_OK, mcp_tx(&drv[0], &after));
    advance(1000);
    TEST_ASSERT_EQUAL(1, mcp_rx(&drv[1], &r));
    TEST_ASSERT_EQUAL_HEX32(0x621, r.id);
}

/* ERRATA-08: Message RAM budget accounts for all 31 silicon-allocated FIFOs (<= 2048 B). */
static void test_errata_08_ram_allocation_all_31_fifos(void) {
    configure(0, 500000, 0, false, MCP_OP_NORMAL);
    TEST_ASSERT_FALSE(emu[0].ram_overflow);
    TEST_ASSERT_EQUAL_UINT32(1520u, emu[0].ram_used);
    TEST_ASSERT_TRUE(emu[0].ram_used <= MCP_RAM_SIZE);

    configure(1, 500000, 2000000, true, MCP_OP_NORMAL);
    TEST_ASSERT_FALSE(emu[1].ram_overflow);
    TEST_ASSERT_EQUAL_UINT32(1996u, emu[1].ram_used);
    TEST_ASSERT_TRUE(emu[1].ram_used <= MCP_RAM_SIZE);
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_reset_values);
    RUN_TEST(test_bittiming);
    RUN_TEST(test_classic_tx_rx_and_tef);
    RUN_TEST(test_ext_and_fd);
    RUN_TEST(test_fd_len_rounding);
    RUN_TEST(test_rate_mismatch_errors);
    RUN_TEST(test_listen_only_no_ack_passive);
    RUN_TEST(test_bit_errors_busoff_and_recovery);
    RUN_TEST(test_tx_rejected_in_listen_only);
    RUN_TEST(test_rx_overflow);
    RUN_TEST(test_txq_full);
    RUN_TEST(test_internal_loopback);
    RUN_TEST(test_read_crc_and_corruption);
    RUN_TEST(test_write_safe_bad_crc_ignored);
    RUN_TEST(test_config_regs_locked_outside_config);
    RUN_TEST(test_ram_overflow_refused);
    RUN_TEST(test_filter_ext_only);
    RUN_TEST(test_arbitration_order);
    RUN_TEST(test_timestamps_monotonic);
    RUN_TEST(test_errata_01_spi_clock_limit);
    RUN_TEST(test_errata_02_crc_protected_config_and_write_crc);
    RUN_TEST(test_errata_03_ram_ecc_init_and_ded_fault);
    RUN_TEST(test_errata_04_osc_startup_oscrdy_delay);
    RUN_TEST(test_errata_05_fifo_single_byte_uinc_txreq);
    RUN_TEST(test_errata_06_rx_overflow_sticky_clear_and_drain);
    RUN_TEST(test_errata_07_tx_abort_and_fifo_reset_coherence);
    RUN_TEST(test_errata_08_ram_allocation_all_31_fifos);
    return UNITY_END();
}
