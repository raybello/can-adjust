/* Engine integration: real driver + engine against emulated controllers in a simulated world. */
#include <stdio.h>
#include <stdlib.h>

#include "ca/diag.h"
#include "ca/engine.h"
#include "ca/sim.h"
#include "rtn_builder.h"
#include "support.h"

static sim_world_t world;
static engine_t *eng;
static uint8_t payload[16384];

static int spi0(void *ctx, const uint8_t *tx, uint8_t *rx, size_t n) { return sim_world_spi(ctx, 0, tx, rx, n); }
static int spi1(void *ctx, const uint8_t *tx, uint8_t *rx, size_t n) { return sim_world_spi(ctx, 1, tx, rx, n); }

static void pin_cb(void *ctx, int pin_bus, bool lvl) {
    if (lvl && eng && (pin_bus & 1)) engine_notify_irq(eng, pin_bus >> 1); /* INT1 = RX */
    (void)ctx;
}

static void boot(const char *scenario, bool auto_baud, bool auto_pass, uint32_t nominal) {
    test_clock_install(1000000);
    TEST_ASSERT_EQUAL(CA_OK, sim_world_init(&world, scenario, g_test_now));
    sim_world_set_pin_cb(&world, pin_cb, NULL);
    engine_cfg_t c = {0};
    c.spi[0] = (mcp_spi_t){spi0, &world};
    c.spi[1] = (mcp_spi_t){spi1, &world};
    for (int b = 0; b < 2; b++) {
        c.bus[b].nominal_bps = nominal;
        c.bus[b].auto_baud = auto_baud;
    }
    c.auto_pass = auto_pass;
    TEST_ASSERT_EQUAL(CA_OK, engine_create(&eng, &c));
}

void setUp(void) {}
void tearDown(void) {
    engine_destroy(eng);
    eng = NULL;
    sim_world_deinit(&world);
    test_clock_uninstall();
}

static void run(uint64_t us) {
    uint64_t end = g_test_now + us;
    while (g_test_now < end) {
        g_test_now += 100;
        sim_world_advance(&world, g_test_now);
        engine_poll(eng, g_test_now);
    }
}

/* Run until an event of `type` arrives (others discarded); returns payload length or -1. */
static int wait_event(uint8_t type, eng_evt_t *out, uint64_t max_us) {
    uint64_t end = g_test_now + max_us;
    while (g_test_now < end) {
        run(1000);
        eng_evt_t ev;
        int n;
        while ((n = engine_next_event(eng, &ev, payload, sizeof payload)) >= 0) {
            if (ev.type == type) {
                *out = ev;
                return n;
            }
        }
    }
    return -1;
}

static int veh_state(const char *key) {
    char buf[600], k[64];
    sim_world_status(&world, buf, sizeof buf);
    snprintf(k, sizeof k, "%s=", key);
    char *p = strstr(buf, k);
    return p ? atoi(p + strlen(k)) : -999;
}

static int tool_result(void) { return veh_state("tool_result"); }
static int tool_done(void) { return veh_state("tool_done"); }

/* ------------------------------------------------------------ tests */
static void test_autobaud_500k(void) {
    boot("idle", true, false, 125000);
    eng_evt_t ev;
    TEST_ASSERT_TRUE(wait_event(ENG_EV_AUTOBAUD, &ev, 3000000) >= 0);
    TEST_ASSERT_EQUAL(CA_OK, ev.status);
    TEST_ASSERT_EQUAL(0, ev.bus);
    TEST_ASSERT_EQUAL(500000, ev.nominal_bps);
    TEST_ASSERT_FALSE(ev.fd);
}

static void test_autobaud_250k(void) {
    boot("baud250", true, false, 500000);
    eng_evt_t ev;
    TEST_ASSERT_TRUE(wait_event(ENG_EV_AUTOBAUD, &ev, 4000000) >= 0);
    TEST_ASSERT_EQUAL(250000, ev.nominal_bps);
}

static void test_autobaud_fd(void) {
    boot("fd_vehicle", true, false, 500000);
    eng_evt_t ev;
    TEST_ASSERT_TRUE(wait_event(ENG_EV_AUTOBAUD, &ev, 4000000) >= 0);
    TEST_ASSERT_EQUAL(CA_OK, ev.status);
    TEST_ASSERT_EQUAL(500000, ev.nominal_bps);
    TEST_ASSERT_EQUAL(2000000, ev.data_bps);
    TEST_ASSERT_TRUE(ev.fd);
}

static void test_idle_stats_and_frames(void) {
    boot("idle", false, false, 500000);
    run(2000000);
    eng_status_t st;
    engine_status(eng, &st);
    TEST_ASSERT_EQUAL(ENG_MODE_IDLE, st.mode);
    TEST_ASSERT_TRUE(st.bus[0].rx_fps > 500);
    TEST_ASSERT_TRUE(st.bus[0].load_x10 > 100);
    TEST_ASSERT_EQUAL(56, st.ids_tracked);
    TEST_ASSERT_TRUE(ca_ring_count(engine_frames(eng)) > 1000 || st.frame_ring_dropped > 0);
    idstat_t s[64];
    uint32_t cur = 0;
    int n = engine_idstats_collect(eng, s, 64, true, &cur);
    TEST_ASSERT_EQUAL(56, n);
}

static void test_pass_through_bridges_tool_session(void) {
    boot("tool_read_dtcs", false, false, 500000);
    TEST_ASSERT_EQUAL(CA_OK, engine_set_mode(eng, ENG_MODE_PASS_THROUGH));
    for (int i = 0; i < 100 && !tool_done(); i++) run(100000);
    TEST_ASSERT_EQUAL(1, tool_done());
    TEST_ASSERT_EQUAL(0, tool_result());
    eng_status_t st;
    engine_status(eng, &st);
    TEST_ASSERT_TRUE(st.lat_count > 100);
    TEST_ASSERT_TRUE(st.lat_p99_us < 1000);
    TEST_ASSERT_TRUE(st.tool_active);
}

static void test_auto_pass_on_tool_traffic(void) {
    boot("tool_read_dtcs", false, true, 500000);
    for (int i = 0; i < 100 && !tool_done(); i++) run(100000);
    TEST_ASSERT_EQUAL(ENG_MODE_PASS_THROUGH, engine_mode(eng));
    TEST_ASSERT_EQUAL(0, tool_result());
}

static void test_rules_block_clear_dtcs(void) {
    boot("tool_clear_dtcs", false, false, 500000);
    eng_rule_t r[2] = {0};
    /* block OBD service 0x04 (functional) and UDS 0x14 toward the vehicle */
    r[0] = (eng_rule_t){.id = 1, .dir = RULE_DIR_T2V, .action = RULE_BLOCK, .enabled = true, .can_id = 0, .mask = 0,
                        .match_payload = true, .isotp_offset = true, .payload_offset = 0, .payload_value = 0x04, .payload_mask = 0xFF};
    r[1] = r[0];
    r[1].id = 2;
    r[1].payload_value = 0x14;
    TEST_ASSERT_EQUAL(CA_OK, engine_set_rules(eng, RULE_PASS, r, 2));
    TEST_ASSERT_EQUAL(CA_OK, engine_set_mode(eng, ENG_MODE_PASS_THROUGH));
    for (int i = 0; i < 60 && !tool_done(); i++) run(100000);
    TEST_ASSERT_EQUAL(1, veh_state("mil"));          /* clear never reached the car */
    TEST_ASSERT_EQUAL(2, veh_state("engine_dtcs"));
    TEST_ASSERT_NOT_EQUAL(0, tool_result());         /* the tool timed out on 0x14 */
    eng_rule_t got[4];
    int n = engine_get_rules(eng, NULL, got, 4);
    TEST_ASSERT_EQUAL(2, n);
    TEST_ASSERT_TRUE(got[0].hits >= 1);
    TEST_ASSERT_TRUE(got[1].hits >= 1);
    eng_status_t st;
    engine_status(eng, &st);
    TEST_ASSERT_TRUE(st.bus[1].blocked_total >= 2);
}

static void test_isotp_aware_block_multiframe(void) {
    /* block VIN reads (09 02) answered multi-frame: the CFs and FC must be blocked too */
    boot("tool_read_dtcs", false, false, 500000);
    eng_rule_t r = {.id = 1, .dir = RULE_DIR_V2T, .action = RULE_BLOCK, .enabled = true, .can_id = 0x7E8, .mask = 0x7FF,
                    .match_payload = true, .isotp_offset = true, .payload_offset = 0, .payload_value = 0x49, .payload_mask = 0xFF};
    engine_set_rules(eng, RULE_PASS, &r, 1);
    engine_set_mode(eng, ENG_MODE_PASS_THROUGH);
    for (int i = 0; i < 100 && !tool_done(); i++) run(100000);
    TEST_ASSERT_NOT_EQUAL(0, tool_result()); /* VIN step failed */
    eng_status_t st;
    engine_status(eng, &st);
    /* The First Frame is blocked; the tool therefore never sends Flow Control, so the
     * ECU never sends Consecutive Frames. Retries of the FF are blocked too. */
    TEST_ASSERT_TRUE(st.bus[0].blocked_total >= 1);
    TEST_ASSERT_EQUAL(1, veh_state("engine_dtcs") >= 0);
}

static int job(uint8_t type, uint32_t tx, uint32_t rx, const uint8_t *d, uint16_t n, eng_evt_t *ev) {
    static eng_job_t j;
    memset(&j, 0, sizeof j);
    j.type = type;
    j.tx_id = tx;
    j.rx_id = rx;
    j.len = n;
    j.token = 42;
    memcpy(j.data, d, n);
    TEST_ASSERT_EQUAL(CA_OK, engine_submit_job(eng, &j));
    return wait_event(ENG_EV_JOB, ev, 10000000);
}

static void test_scanner_vin_dtcs_modules(void) {
    boot("abs_fault", false, false, 500000);
    eng_evt_t ev;
    uint8_t q[] = {0x09, 0x02};
    int n = job(ENG_JOB_FUNC, 0, 0, q, 2, &ev);
    TEST_ASSERT_TRUE(n > 0);
    TEST_ASSERT_EQUAL(CA_OK, ev.status);
    TEST_ASSERT_EQUAL(ENG_MODE_SCANNER, engine_mode(eng));
    char vin[18];
    TEST_ASSERT_EQUAL(CA_OK, diag_parse_vin(payload + 6, ca_rd_u16le(payload + 4), vin));
    TEST_ASSERT_EQUAL_STRING("1HGCM82633ASIM001", vin);

    uint8_t q3[] = {0x03};
    n = job(ENG_JOB_FUNC, 0, 0, q3, 1, &ev);
    diag_dtc_t d[8];
    int nd = diag_parse_obd_dtcs(payload + 6, ca_rd_u16le(payload + 4), ca_rd_u32le(payload), d, 8);
    TEST_ASSERT_EQUAL(2, nd);
    char s[12];
    diag_dtc_format(d[0].code, false, s);
    TEST_ASSERT_EQUAL_STRING("P0301", s);

    uint8_t q19[] = {0x19, 0x02, 0xFF};
    n = job(ENG_JOB_PHYS, 0x760, 0x768, q19, 3, &ev);
    nd = diag_parse_uds_dtcs(payload + 6, ca_rd_u16le(payload + 4), 0x768, d, 8);
    TEST_ASSERT_EQUAL(1, nd);
    diag_dtc_format(d[0].code, true, s);
    TEST_ASSERT_EQUAL_STRING("C0035", s);

    eng_job_t scan = {0};
    scan.type = ENG_JOB_SCAN;
    TEST_ASSERT_EQUAL(CA_OK, engine_submit_job(eng, &scan));
    n = wait_event(ENG_EV_JOB, &ev, 10000000);
    TEST_ASSERT_EQUAL(ENG_JOB_SCAN, ev.sub);
    TEST_ASSERT_EQUAL(60, n); /* 6 modules x 10 bytes */
}

static void test_scanner_29bit_multiframe_fd(void) {
    boot("ext29", false, false, 500000);
    eng_evt_t ev;
    eng_job_t j = {0};
    j.type = ENG_JOB_PHYS;
    j.ext = true;
    j.tx_id = 0x18DA10F1;
    j.rx_id = 0x18DAF110;
    j.data[0] = 0x22; j.data[1] = 0xF1; j.data[2] = 0x90;
    j.len = 3;
    TEST_ASSERT_EQUAL(CA_OK, engine_submit_job(eng, &j));
    TEST_ASSERT_TRUE(wait_event(ENG_EV_JOB, &ev, 5000000) > 0);
    char vin[18];
    TEST_ASSERT_EQUAL(CA_OK, diag_parse_uds_vin(payload + 6, ca_rd_u16le(payload + 4), vin));
    TEST_ASSERT_EQUAL_STRING("1FUJGLDR9CLSIM029", vin);
}

static void test_scanner_refused_while_tool_active(void) {
    boot("tool_read_dtcs", false, true, 500000);
    run(1500000);
    TEST_ASSERT_EQUAL(ENG_MODE_PASS_THROUGH, engine_mode(eng));
    eng_job_t j = {0};
    j.type = ENG_JOB_FUNC;
    j.data[0] = 0x03;
    j.len = 1;
    TEST_ASSERT_EQUAL(CA_ERR_BUSY, engine_submit_job(eng, &j));
}

static void test_pid_polling(void) {
    boot("drive_cycle", false, false, 500000);
    uint8_t pids[] = {0x0C, 0x0D, 0x05};
    TEST_ASSERT_EQUAL(CA_OK, engine_pid_poll(eng, 0, false, pids, 3, 200));
    eng_evt_t ev;
    int n = wait_event(ENG_EV_SIGNAL, &ev, 2000000);
    if (n <= 0) {
        eng_status_t st;
        engine_status(eng, &st);
        printf("mode=%d rx=%u tx=%u n=%d\n", st.mode, (unsigned)st.bus[0].rx_total, (unsigned)st.bus[0].tx_total, n);
    }
    TEST_ASSERT_TRUE(n > 0);
    uint32_t k, off = 0;
    const uint8_t *rpm = NULL;
    while (off + 6 <= (uint32_t)n && !rpm) {
        uint16_t len = ca_rd_u16le(payload + off + 4);
        rpm = diag_parse_pid(payload + off + 6, len, 0x0C, &k);
        off += 6u + len;
    }
    TEST_ASSERT_NOT_NULL(rpm);
    TEST_ASSERT_TRUE(((rpm[0] << 8) | rpm[1]) / 4 > 700);
}

static void test_learn_ring_captures_diag(void) {
    boot("tool_brake_bleed", false, false, 500000);
    engine_set_mode(eng, ENG_MODE_LEARN);
    run(3000000);
    ca_ring_t *lr = engine_learn(eng);
    TEST_ASSERT_TRUE(ca_ring_count(lr) > 4);
    ca_frame_t f;
    while (ca_ring_pop(lr, &f)) TEST_ASSERT_TRUE(diag_is_diag_id(f.id, f.flags & CA_F_EXT));
}

static uint32_t build_bleed(uint8_t *img) {
    rb_t b;
    rb_init(&b);
    rb_cleanup(&b, 0x760, 0x768, false);
    rb_progress(&b, 0, "entering extended session");
    uint8_t s3[] = {0x10, 0x03};
    rb_req_bytes(&b, 0x760, 0x768, s3, 2);
    rb_tp(&b, 0x760, 2000);
    const char *ch[] = {"Ready", "Cancel"};
    rb_prompt(&b, "Have a helper press the brake pedal", 1, 2, ch);
    rb_setvar(&b, 0, 1);
    uint16_t L_wheel = (uint16_t)rb_pc(&b);
    uint8_t t_start[] = {0, 4, 0x31, 0x01, 0x02, 0x00, 1, 0, 3, 1};
    rb_req(&b, 0x760, 0x768, RTN_REQ_TEMPLATE, rb_blob(&b, t_start, sizeof t_start), RTN_REF_NONE, 0, RTN_REF_NONE);
    uint16_t L_poll = (uint16_t)rb_pc(&b);
    rb_u32op(&b, RTN_OP_WAIT, 500);
    uint8_t poll[] = {0x31, 0x03, 0x02, 0x00};
    rb_req_bytes(&b, 0x760, 0x768, poll, 4);
    uint8_t done[] = {0x71, 0x03, 0x02, 0x00, 0x00}, mask[] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    uint8_t eo[4];
    ca_wr_u16le(eo, rb_pattern(&b, done, mask, 5));
    ca_wr_u16le(eo + 2, L_poll);
    rb_op(&b, RTN_OP_EXPECT, eo, 4);
    uint8_t t_stop[] = {0, 4, 0x31, 0x02, 0x02, 0x00, 1, 0, 3, 1};
    rb_req(&b, 0x760, 0x768, RTN_REQ_TEMPLATE, rb_blob(&b, t_stop, sizeof t_stop), RTN_REF_NONE, 0, RTN_REF_NONE);
    rb_add(&b, 0, 1);
    rb_jump_if(&b, 0, 2, 5, L_wheel);
    rb_op(&b, RTN_OP_TP_STOP, NULL, 0);
    uint8_t s1[] = {0x10, 0x01};
    rb_req_bytes(&b, 0x760, 0x768, s1, 2);
    uint8_t ro[3] = {0};
    ca_wr_u16le(ro + 1, rb_str(&b, "brake bleed complete"));
    rb_op(&b, RTN_OP_RESULT, ro, 3);
    return rb_build(&b, img, RTN_FLAG_MODIFIES_VEHICLE | RTN_FLAG_REQUIRE_STATIONARY, RTN_SYS_ABS, "Brake bleed (ABS)",
                    "1HGCM826*");
}

static void test_routine_brake_bleed_replay(void) {
    boot("idle", false, false, 500000);
    static uint8_t img[RTN_MAX_IMAGE];
    uint32_t len = build_bleed(img);
    rtn_info_t info;
    TEST_ASSERT_EQUAL(CA_OK, rtn_validate(img, len, &info));
    TEST_ASSERT_EQUAL(CA_OK, engine_routine_start(eng, img, len, "1HGCM82633ASIM001", 7));
    TEST_ASSERT_EQUAL(ENG_MODE_ROUTINE, engine_mode(eng));
    eng_evt_t ev;
    bool prompted = false, done = false;
    for (int i = 0; i < 600 && !done; i++) {
        run(100000);
        int n;
        while ((n = engine_next_event(eng, &ev, payload, sizeof payload)) >= 0) {
            if (ev.type != ENG_EV_ROUTINE) continue;
            if (ev.rtn.state == RTN_ST_PROMPT) {
                prompted = true;
                TEST_ASSERT_EQUAL(2, ev.rtn.n_choices);
                TEST_ASSERT_EQUAL(CA_OK, engine_routine_input(eng, 0));
            }
            if (ev.rtn.state == RTN_ST_DONE || ev.rtn.state == RTN_ST_FAILED || ev.rtn.state == RTN_ST_ABORTED) {
                done = true;
                TEST_ASSERT_EQUAL_MESSAGE(RTN_RES_OK, ev.rtn.result, ev.rtn.text);
            }
        }
    }
    TEST_ASSERT_TRUE(prompted);
    TEST_ASSERT_TRUE(done);
    TEST_ASSERT_EQUAL(15, veh_state("bleed_mask"));
    run(10000);
    TEST_ASSERT_EQUAL(ENG_MODE_SCANNER, engine_mode(eng));
}

static void test_routine_vin_mismatch_refused(void) {
    boot("ext29", false, false, 500000);
    static uint8_t img[RTN_MAX_IMAGE];
    uint32_t len = build_bleed(img);
    TEST_ASSERT_EQUAL(CA_ERR_STATE, engine_routine_start(eng, img, len, "1FUJGLDR9CLSIM029", 7));
}

static void test_routine_precondition_moving(void) {
    boot("drive_cycle", false, false, 500000);
    run(3000000); /* speed > 0 */
    static uint8_t img[RTN_MAX_IMAGE];
    uint32_t len = build_bleed(img);
    TEST_ASSERT_EQUAL(CA_OK, engine_routine_start(eng, img, len, NULL, 7));
    eng_evt_t ev;
    for (int i = 0; i < 50; i++) {
        TEST_ASSERT_TRUE(wait_event(ENG_EV_ROUTINE, &ev, 2000000) >= 0);
        if (ev.rtn.state != RTN_ST_RUNNING) break;
    }
    TEST_ASSERT_EQUAL(RTN_ST_FAILED, ev.rtn.state);
    TEST_ASSERT_EQUAL(RTN_RES_PRECONDITION, ev.rtn.result);
    TEST_ASSERT_EQUAL(0, veh_state("bleed_mask"));
}

static void test_routine_security_access_stops(void) {
    boot("idle", false, false, 500000);
    rb_t b;
    rb_init(&b);
    rb_cleanup(&b, 0x752, 0x75A, false);
    uint8_t s3[] = {0x10, 0x03}, sa[] = {0x27, 0x01};
    rb_req_bytes(&b, 0x752, 0x75A, s3, 2);
    rb_req_bytes(&b, 0x752, 0x75A, sa, 2);
    static uint8_t img[RTN_MAX_IMAGE];
    uint32_t len = rb_build(&b, img, RTN_FLAG_SECURITY_ACCESS, RTN_SYS_BODY, "EPB service", NULL);
    TEST_ASSERT_EQUAL(CA_OK, engine_routine_start(eng, img, len, NULL, 9));
    eng_evt_t ev;
    for (int i = 0; i < 20; i++) {
        TEST_ASSERT_TRUE(wait_event(ENG_EV_ROUTINE, &ev, 2000000) >= 0);
        if (ev.rtn.state != RTN_ST_RUNNING) break;
    }
    TEST_ASSERT_EQUAL(RTN_RES_SECURITY, ev.rtn.result);
    TEST_ASSERT_NOT_NULL(strstr(ev.rtn.text, "0x27"));
    TEST_ASSERT_EQUAL(0, veh_state("epb_service"));
}

static void test_routine_abort_cleans_up(void) {
    boot("idle", false, false, 500000);
    static uint8_t img[RTN_MAX_IMAGE];
    uint32_t len = build_bleed(img);
    TEST_ASSERT_EQUAL(CA_OK, engine_routine_start(eng, img, len, NULL, 7));
    run(500000);
    TEST_ASSERT_EQUAL(CA_OK, engine_routine_abort(eng));
    eng_evt_t ev;
    do {
        TEST_ASSERT_TRUE(wait_event(ENG_EV_ROUTINE, &ev, 1000000) >= 0);
    } while (ev.rtn.state == RTN_ST_RUNNING || ev.rtn.state == RTN_ST_PROMPT);
    TEST_ASSERT_EQUAL(RTN_ST_ABORTED, ev.rtn.state);
}

/* RTN1 produced by the TypeScript compiler (@canadjust/core) from a learned session. */
static void test_ts_compiled_fixture_runs(void) {
    FILE *f = fopen(CA_FIXTURES "/brake_bleed.rtn", "rb");
    TEST_ASSERT_NOT_NULL_MESSAGE(f, "fixture missing: run the core e2e tests with UPDATE_FIXTURES=1");
    static uint8_t img[RTN_MAX_IMAGE];
    uint32_t n = (uint32_t)fread(img, 1, sizeof img, f);
    fclose(f);
    rtn_info_t info;
    TEST_ASSERT_EQUAL(CA_OK, rtn_validate(img, n, &info));
    boot("idle", false, false, 500000);
    TEST_ASSERT_EQUAL(CA_OK, engine_routine_start(eng, img, n, "1HGCM82633ASIM001", 1));
    eng_evt_t ev;
    bool done = false;
    for (int i = 0; i < 900 && !done; i++) {
        run(100000);
        while (engine_next_event(eng, &ev, payload, sizeof payload) >= 0) {
            if (ev.type != ENG_EV_ROUTINE) continue;
            if (ev.rtn.state == RTN_ST_PROMPT) engine_routine_input(eng, 0);
            if (ev.rtn.state >= RTN_ST_DONE) {
                done = true;
                TEST_ASSERT_EQUAL_MESSAGE(RTN_RES_OK, ev.rtn.result, ev.rtn.text);
            }
        }
    }
    TEST_ASSERT_TRUE(done);
    TEST_ASSERT_EQUAL(15, veh_state("bleed_mask"));
}

static void test_bus_off_event(void) {
    /* alone on a corrupting bus: every attempt is an error, TEC climbs to bus-off */
    boot("silent", false, false, 500000);
    engine_set_mode(eng, ENG_MODE_SCANNER);
    sim_world_fault(&world, "errors:vehicle:1000");
    uint8_t q[] = {0x01, 0x00};
    eng_job_t j = {0};
    j.type = ENG_JOB_FUNC;
    memcpy(j.data, q, 2);
    j.len = 2;
    engine_submit_job(eng, &j);
    eng_evt_t ev;
    bool off = false;
    for (int i = 0; i < 50 && !off; i++) {
        if (wait_event(ENG_EV_BUS, &ev, 100000) >= 0 && ev.sub == ENG_BUS_OFF) off = true;
    }
    TEST_ASSERT_TRUE(off);
}

static void test_can2_termination_policy_and_toggle(void) {
    /* H1/Q1 default-on policy at boot before any setter is invoked */
    TEST_ASSERT_TRUE(ca_hal_get_can2_term());

    /* Direct HAL runtime toggle */
    ca_hal_set_can2_term(false);
    TEST_ASSERT_FALSE(ca_hal_get_can2_term());
    ca_hal_set_can2_term(true);
    TEST_ASSERT_TRUE(ca_hal_get_can2_term());

    /* Engine bus config drives the HAL on CAN2 (TOOL), never on CAN1 (VEHICLE) */
    boot("idle", false, false, 500000);
    eng_bus_cfg_t tool_cfg = {0};
    TEST_ASSERT_EQUAL(CA_OK, engine_get_bus_cfg(eng, CA_BUS_TOOL, &tool_cfg));
    tool_cfg.termination = false;
    TEST_ASSERT_EQUAL(CA_OK, engine_set_bus_cfg(eng, CA_BUS_TOOL, &tool_cfg));
    TEST_ASSERT_FALSE(ca_hal_get_can2_term());
    TEST_ASSERT_EQUAL(CA_OK, engine_get_bus_cfg(eng, CA_BUS_TOOL, &tool_cfg));
    TEST_ASSERT_FALSE(tool_cfg.termination);

    tool_cfg.termination = true;
    TEST_ASSERT_EQUAL(CA_OK, engine_set_bus_cfg(eng, CA_BUS_TOOL, &tool_cfg));
    TEST_ASSERT_TRUE(ca_hal_get_can2_term());
    TEST_ASSERT_EQUAL(CA_OK, engine_get_bus_cfg(eng, CA_BUS_TOOL, &tool_cfg));
    TEST_ASSERT_TRUE(tool_cfg.termination);

    /* CAN1 (vehicle side) must never enable termination */
    eng_bus_cfg_t veh_cfg = {0};
    TEST_ASSERT_EQUAL(CA_OK, engine_get_bus_cfg(eng, CA_BUS_VEHICLE, &veh_cfg));
    veh_cfg.termination = true;
    TEST_ASSERT_EQUAL(CA_OK, engine_set_bus_cfg(eng, CA_BUS_VEHICLE, &veh_cfg));
    TEST_ASSERT_EQUAL(CA_OK, engine_get_bus_cfg(eng, CA_BUS_VEHICLE, &veh_cfg));
    TEST_ASSERT_FALSE(veh_cfg.termination);
    TEST_ASSERT_TRUE(ca_hal_get_can2_term());
}

int main(void) {
    setenv("CA_QUIET", "1", 1);
    UNITY_BEGIN();
    RUN_TEST(test_can2_termination_policy_and_toggle);
    RUN_TEST(test_autobaud_500k);
    RUN_TEST(test_autobaud_250k);
    RUN_TEST(test_autobaud_fd);
    RUN_TEST(test_idle_stats_and_frames);
    RUN_TEST(test_pass_through_bridges_tool_session);
    RUN_TEST(test_auto_pass_on_tool_traffic);
    RUN_TEST(test_rules_block_clear_dtcs);
    RUN_TEST(test_isotp_aware_block_multiframe);
    RUN_TEST(test_scanner_vin_dtcs_modules);
    RUN_TEST(test_scanner_29bit_multiframe_fd);
    RUN_TEST(test_scanner_refused_while_tool_active);
    RUN_TEST(test_pid_polling);
    RUN_TEST(test_learn_ring_captures_diag);
    RUN_TEST(test_routine_brake_bleed_replay);
    RUN_TEST(test_routine_vin_mismatch_refused);
    RUN_TEST(test_routine_precondition_moving);
    RUN_TEST(test_routine_security_access_stops);
    RUN_TEST(test_routine_abort_cleans_up);
    RUN_TEST(test_ts_compiled_fixture_runs);
    RUN_TEST(test_bus_off_event);
    return UNITY_END();
}
