/*
 * Bench vehicle (`sim-ecu`) host unit tests (CADJ-29 / P3.3):
 * Verifies that `sim_ecu_t` bridges `vecu` (sim_vehicle_t) onto a physical
 * MCP2518FD CAN channel (modeled here by mcp_emu_t on an external physical
 * bus segment, talking to a peer MCP2518FD tester/scanner).
 */
#include <string.h>

#include "ca/isotp.h"
#include "ca/mcp2518fd.h"
#include "ca/mcp2518fd_emu.h"
#include "ca/sim_ecu.h"
#include "support.h"

static vbus_t phys_bus;
static mcp_emu_t emu_ecu;  /* MCP2518FD on the sim-ecu bench board */
static mcp_emu_t emu_peer; /* MCP2518FD on the peer can-adjust / scanner */
static mcp_t peer_drv;
static sim_ecu_t se;

static int spi_cb(void *ctx, const uint8_t *tx, uint8_t *rx, size_t n) {
    mcp_emu_t *e = ctx;
    mcp_emu_set_time(e, g_test_now);
    return mcp_emu_spi(e, tx, rx, n);
}

static void step(uint64_t us) {
    uint64_t end = g_test_now + us;
    while (g_test_now < end) {
        g_test_now += 250;
        mcp_emu_set_time(&emu_ecu, g_test_now);
        mcp_emu_set_time(&emu_peer, g_test_now);
        vbus_advance(&phys_bus, g_test_now);
        mcp_emu_service(&emu_ecu);
        mcp_emu_service(&emu_peer);
        sim_ecu_poll(&se, g_test_now);
    }
}

void setUp(void) {
    test_clock_install(1000000);
    vbus_init(&phys_bus);
    mcp_emu_init(&emu_ecu, &phys_bus, "sim_ecu_mcp", 40000000);
    mcp_emu_init(&emu_peer, &phys_bus, "peer_mcp", 40000000);
    mcp_spi_t sp_peer = {spi_cb, &emu_peer};
    TEST_ASSERT_EQUAL(CA_OK, mcp_init(&peer_drv, &sp_peer, 0));
}

void tearDown(void) {
    sim_ecu_deinit(&se);
    test_clock_uninstall();
}

static void cfg_peer(uint32_t nbps, uint32_t dbps, bool fd) {
    mcp_cfg_t c = {.sysclk_hz = 40000000, .nominal_bps = nbps, .data_bps = dbps, .fd = fd, .op = MCP_OP_NORMAL};
    TEST_ASSERT_EQUAL(CA_OK, mcp_configure(&peer_drv, &c));
}

static void test_sim_ecu_broadcast_forwarded_to_bus(void) {
    cfg_peer(500000, 0, false);
    mcp_spi_t sp_ecu = {spi_cb, &emu_ecu};
    TEST_ASSERT_EQUAL(CA_OK, sim_ecu_init(&se, &sp_ecu, 0, "drive_cycle", 40000000, g_test_now));
    TEST_ASSERT_TRUE(se.ready);
    TEST_ASSERT_EQUAL_UINT32(17, (uint32_t)strlen(sim_ecu_vin(&se)));

    step(50000); /* 50 ms of simulated vehicle broadcast */
    int rx_cnt = 0;
    ca_frame_t f;
    while (mcp_rx(&peer_drv, &f) == 1) rx_cnt++;
    TEST_ASSERT_TRUE(rx_cnt >= 10);
    TEST_ASSERT_TRUE(se.tx_to_bus >= 10);
    TEST_ASSERT_EQUAL_UINT32(0, se.txq_dropped);
}

typedef struct {
    mcp_t *mcp;
    uint8_t rsp[64];
    size_t len;
    bool got;
} peer_tp_ctx_t;

static int peer_isotp_send(void *ctx, const ca_frame_t *f) {
    peer_tp_ctx_t *p = ctx;
    return mcp_tx(p->mcp, f);
}

static void peer_isotp_rx(void *ctx, isotp_link_t *l, const uint8_t *data, uint32_t len) {
    (void)l;
    peer_tp_ctx_t *p = ctx;
    size_t n = len < sizeof p->rsp ? len : sizeof p->rsp;
    memcpy(p->rsp, data, n);
    p->len = n;
    p->got = true;
}

static void test_sim_ecu_bidirectional_obd_and_multiframe_vin(void) {
    cfg_peer(500000, 0, false);
    mcp_spi_t sp_ecu = {spi_cb, &emu_ecu};
    TEST_ASSERT_EQUAL(CA_OK, sim_ecu_init(&se, &sp_ecu, 0, "idle", 40000000, g_test_now));

    /* 1. Single-frame OBD-II Mode 01 PID 0x0C (Engine RPM) to 0x7E0 -> response on 0x7E8 */
    ca_frame_t req = {0};
    req.id = 0x7E0;
    req.len = 8;
    req.data[0] = 0x02;
    req.data[1] = 0x01;
    req.data[2] = 0x0C;
    TEST_ASSERT_EQUAL(CA_OK, mcp_tx(&peer_drv, &req));

    bool got_rpm = false;
    for (int i = 0; i < 40 && !got_rpm; i++) {
        step(2000);
        ca_frame_t r;
        while (mcp_rx(&peer_drv, &r) == 1) {
            if (r.id == 0x7E8 && r.data[1] == 0x41 && r.data[2] == 0x0C) got_rpm = true;
        }
    }
    TEST_ASSERT_TRUE_MESSAGE(got_rpm, "did not receive Mode 01 PID 0x0C response from sim-ecu");
    TEST_ASSERT_TRUE(se.rx_from_bus >= 1);

    /* 2. Multi-frame ISO-TP OBD-II Mode 09 PID 0x02 (VIN) */
    uint8_t tx_buf[64], rx_buf[128];
    peer_tp_ctx_t tp_ctx = {.mcp = &peer_drv};
    isotp_link_t tp = {0};
    isotp_cfg_t tcfg;
    isotp_cfg_default(&tcfg, 0x7E0, 0x7E8, false);
    tp.send = peer_isotp_send;
    tp.on_rx = peer_isotp_rx;
    tp.ctx = &tp_ctx;
    isotp_init(&tp, &tcfg, tx_buf, sizeof tx_buf, rx_buf, sizeof rx_buf);

    uint8_t vin_req[2] = {0x09, 0x02};
    TEST_ASSERT_EQUAL(CA_OK, isotp_send(&tp, vin_req, sizeof vin_req, g_test_now));

    for (int i = 0; i < 100 && !tp_ctx.got; i++) {
        step(2000);
        ca_frame_t r;
        while (mcp_rx(&peer_drv, &r) == 1) {
            if (r.id == 0x7E8) isotp_on_frame(&tp, &r, g_test_now);
        }
        isotp_poll(&tp, g_test_now);
    }
    TEST_ASSERT_TRUE_MESSAGE(tp_ctx.got, "did not receive multi-frame VIN from sim-ecu");
    TEST_ASSERT_TRUE(tp_ctx.len >= 20);
    TEST_ASSERT_EQUAL_HEX8(0x49, tp_ctx.rsp[0]);
    TEST_ASSERT_EQUAL_HEX8(0x02, tp_ctx.rsp[1]);
    TEST_ASSERT_EQUAL_MEMORY(sim_ecu_vin(&se), tp_ctx.rsp + 3, 17);
}

static void test_sim_ecu_scenario_switch_fd_and_250k(void) {
    mcp_spi_t sp_ecu = {spi_cb, &emu_ecu};
    TEST_ASSERT_EQUAL(CA_OK, sim_ecu_init(&se, &sp_ecu, 0, "fd_vehicle", 40000000, g_test_now));
    TEST_ASSERT_TRUE(se.mcp.cfg.fd);
    TEST_ASSERT_EQUAL_UINT32(500000u, se.mcp.cfg.nominal_bps);
    TEST_ASSERT_EQUAL_UINT32(2000000u, se.mcp.cfg.data_bps);
    cfg_peer(500000, 2000000, true);
    step(30000);
    bool saw_fd = false;
    ca_frame_t r;
    while (mcp_rx(&peer_drv, &r) == 1) {
        if (r.flags & CA_F_FDF) saw_fd = true;
    }
    TEST_ASSERT_TRUE(saw_fd);

    /* Switch to 250 kbps classic scenario */
    TEST_ASSERT_EQUAL(CA_OK, sim_ecu_set_scenario(&se, "baud250", g_test_now));
    TEST_ASSERT_FALSE(se.mcp.cfg.fd);
    TEST_ASSERT_EQUAL_UINT32(250000u, se.mcp.cfg.nominal_bps);
    cfg_peer(250000, 0, false);
    step(30000);
    int rx250 = 0;
    while (mcp_rx(&peer_drv, &r) == 1) rx250++;
    TEST_ASSERT_TRUE(rx250 >= 5);

    /* Unknown scenario rejected cleanly */
    TEST_ASSERT_EQUAL(CA_ERR_NOT_FOUND, sim_ecu_set_scenario(&se, "nonexistent", g_test_now));
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_sim_ecu_broadcast_forwarded_to_bus);
    RUN_TEST(test_sim_ecu_bidirectional_obd_and_multiframe_vin);
    RUN_TEST(test_sim_ecu_scenario_switch_fd_and_250k);
    return UNITY_END();
}
