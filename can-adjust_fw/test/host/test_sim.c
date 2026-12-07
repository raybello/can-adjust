/* Simulated vehicle <-> simulated scan tool on one segment (no device in between). */
#include <stdio.h>
#include <stdlib.h>
#include "ca/sim.h"
#include "support.h"

static vbus_t bus;
static sim_vehicle_t *veh;
static sim_tool_t *tool;

void setUp(void) {
    test_clock_install(1000000);
    vbus_init(&bus);
    bus.idle_since = g_test_now;
}
void tearDown(void) {
    sim_tool_destroy(tool);
    sim_vehicle_destroy(veh);
    tool = NULL;
    veh = NULL;
    test_clock_uninstall();
}

static void run(uint64_t max_us) {
    uint64_t end = g_test_now + max_us;
    while (g_test_now < end && !sim_tool_done(tool)) {
        g_test_now += 50;
        sim_vehicle_step(veh, g_test_now);
        sim_tool_step(tool, g_test_now);
        vbus_advance(&bus, g_test_now);
    }
}

static void start(bool ext29, bool fd, sim_tool_script_t s) {
    sim_vehicle_cfg_t c = {.ext29 = ext29, .fd = fd, .broadcast = true, .nominal_bps = 500000, .data_bps = fd ? 2000000 : 0};
    veh = sim_vehicle_create(&bus, &c);
    tool = sim_tool_create(&bus, 500000, fd ? 2000000 : 0, ext29);
    sim_tool_start(tool, s, g_test_now + 1000);
}

static int state_int(const char *key) {
    char buf[512], k[64];
    sim_vehicle_state(veh, buf, sizeof buf);
    snprintf(k, sizeof k, "%s=", key);
    char *p = strstr(buf, k);
    return p ? atoi(p + strlen(k)) : -1;
}

static void test_read_dtcs(void) {
    start(false, false, SIM_TOOL_READ_DTCS);
    run(10000000);
    TEST_ASSERT_TRUE(sim_tool_done(tool));
    TEST_ASSERT_EQUAL(0, sim_tool_result(tool));
}

static void test_read_dtcs_29bit(void) {
    start(true, false, SIM_TOOL_READ_DTCS);
    run(10000000);
    TEST_ASSERT_EQUAL(0, sim_tool_result(tool));
}

static void test_read_dtcs_fd(void) {
    start(false, true, SIM_TOOL_READ_DTCS);
    run(10000000);
    TEST_ASSERT_EQUAL(0, sim_tool_result(tool));
}

static void test_clear(void) {
    start(false, false, SIM_TOOL_CLEAR_DTCS);
    TEST_ASSERT_EQUAL(1, state_int("mil"));
    run(5000000);
    TEST_ASSERT_EQUAL(0, sim_tool_result(tool));
    TEST_ASSERT_EQUAL(0, state_int("mil"));
    TEST_ASSERT_EQUAL(0, state_int("engine_dtcs"));
}

static void test_brake_bleed(void) {
    start(false, false, SIM_TOOL_BRAKE_BLEED);
    run(60000000);
    TEST_ASSERT_TRUE(sim_tool_done(tool));
    TEST_ASSERT_EQUAL(0, sim_tool_result(tool));
    TEST_ASSERT_EQUAL(15, state_int("bleed_mask"));
}

static void test_epb_service(void) {
    start(false, false, SIM_TOOL_EPB_SERVICE);
    run(30000000);
    TEST_ASSERT_EQUAL(0, sim_tool_result(tool));
    TEST_ASSERT_EQUAL(1, state_int("epb_service"));
}

static void test_oil_reset(void) {
    start(false, false, SIM_TOOL_OIL_RESET);
    run(5000000);
    TEST_ASSERT_EQUAL(0, sim_tool_result(tool));
    TEST_ASSERT_EQUAL(1, state_int("oil_reset"));
}

static void test_bus_load_reasonable(void) {
    start(false, false, SIM_TOOL_NONE);
    uint64_t t0 = g_test_now;
    while (g_test_now < t0 + 2000000) {
        g_test_now += 50;
        sim_vehicle_step(veh, g_test_now);
        vbus_advance(&bus, g_test_now);
    }
    double load = (double)bus.busy_us_total / (double)(g_test_now - t0);
    TEST_ASSERT_TRUE(load > 0.15 && load < 0.7);
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_read_dtcs);
    RUN_TEST(test_read_dtcs_29bit);
    RUN_TEST(test_read_dtcs_fd);
    RUN_TEST(test_clear);
    RUN_TEST(test_brake_bleed);
    RUN_TEST(test_epb_service);
    RUN_TEST(test_oil_reset);
    RUN_TEST(test_bus_load_reasonable);
    return UNITY_END();
}
