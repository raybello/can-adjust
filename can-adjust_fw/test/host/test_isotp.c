/* ISO-TP unit tests: two links wired back-to-back through a frame queue. */
#include "ca/diag.h"
#include "ca/isotp.h"
#include "ca/rtn.h"
#include "rtn_builder.h"
#include "support.h"

#define QN 512
typedef struct {
    ca_frame_t q[QN];
    int n;
    bool drop_fc, fail_next;
} wire_t;

static wire_t w_ab, w_ba; /* a->b and b->a */
static isotp_link_t A, B;
static uint8_t atx[70000], arx[70000], btx[70000], brx[70000];
static uint8_t got[70000];
static uint32_t got_len;
static int rx_count, tx_status, rx_err;

static int send_a(void *ctx, const ca_frame_t *f) {
    (void)ctx;
    if (w_ab.fail_next) {
        w_ab.fail_next = false;
        return CA_ERR_AGAIN;
    }
    if (w_ab.n >= QN) return CA_ERR_AGAIN;
    w_ab.q[w_ab.n++] = *f;
    return CA_OK;
}
static int send_b(void *ctx, const ca_frame_t *f) {
    (void)ctx;
    if (w_ba.drop_fc && (f->data[0] >> 4) == 3) return CA_OK;
    if (w_ba.n >= QN) return CA_ERR_AGAIN;
    w_ba.q[w_ba.n++] = *f;
    return CA_OK;
}
static void on_rx(void *ctx, isotp_link_t *l, const uint8_t *d, uint32_t n) {
    (void)ctx;
    (void)l;
    memcpy(got, d, n);
    got_len = n;
    rx_count++;
}
static void on_done(void *ctx, isotp_link_t *l, int st) {
    (void)ctx;
    (void)l;
    tx_status = st;
}
static void on_err(void *ctx, isotp_link_t *l, int st) {
    (void)ctx;
    (void)l;
    rx_err = st;
}

static void setup(bool fd, uint8_t dl, uint8_t bs, uint8_t stmin) {
    memset(&w_ab, 0, sizeof w_ab);
    memset(&w_ba, 0, sizeof w_ba);
    isotp_cfg_t ca, cb;
    isotp_cfg_default(&ca, 0x7E0, 0x7E8, false);
    isotp_cfg_default(&cb, 0x7E8, 0x7E0, false);
    ca.fd = cb.fd = fd;
    ca.tx_dl = cb.tx_dl = dl;
    cb.bs = bs;
    cb.stmin = stmin;
    memset(&A, 0, sizeof A);
    memset(&B, 0, sizeof B);
    A.send = send_a;
    A.on_tx_done = on_done;
    A.on_rx = on_rx;
    B.send = send_b;
    B.on_rx = on_rx;
    B.on_rx_error = on_err;
    isotp_init(&A, &ca, atx, sizeof atx, arx, sizeof arx);
    isotp_init(&B, &cb, btx, sizeof btx, brx, sizeof brx);
    rx_count = 0;
    tx_status = 1;
    rx_err = 0;
    got_len = 0;
}

/* deliver queued frames and drive timers, 100 us per tick */
static void pump(uint64_t us) {
    uint64_t end = g_test_now + us;
    while (g_test_now < end) {
        g_test_now += 100;
        for (int i = 0; i < w_ab.n; i++) isotp_on_frame(&B, &w_ab.q[i], g_test_now);
        w_ab.n = 0;
        for (int i = 0; i < w_ba.n; i++) isotp_on_frame(&A, &w_ba.q[i], g_test_now);
        w_ba.n = 0;
        isotp_poll(&A, g_test_now);
        isotp_poll(&B, g_test_now);
    }
}

void setUp(void) { test_clock_install(1000); }
void tearDown(void) { test_clock_uninstall(); }

static void roundtrip(bool fd, uint8_t dl, uint32_t n, uint8_t bs, uint8_t stmin) {
    setup(fd, dl, bs, stmin);
    static uint8_t msg[70000];
    for (uint32_t i = 0; i < n; i++) msg[i] = (uint8_t)(i * 13 + 7);
    TEST_ASSERT_EQUAL(CA_OK, isotp_send(&A, msg, n, g_test_now));
    pump(n / 4 * 1000 + 200000);
    TEST_ASSERT_EQUAL(1, rx_count);
    TEST_ASSERT_EQUAL(n, got_len);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(msg, got, n);
    TEST_ASSERT_EQUAL(ISOTP_OK, tx_status);
}

static void test_single_frame(void) { roundtrip(false, 8, 7, 0, 0); }
static void test_multi_frame(void) { roundtrip(false, 8, 100, 0, 0); }
static void test_max_classic(void) { roundtrip(false, 8, 4095, 0, 0); }
static void test_escape_length(void) { roundtrip(false, 8, 5000, 0, 0); }
static void test_block_size_and_stmin(void) { roundtrip(false, 8, 300, 4, 2); }
static void test_stmin_us(void) { roundtrip(false, 8, 200, 0, 0xF5); }
static void test_fd_sf_escape(void) { roundtrip(true, 64, 62, 0, 0); }
static void test_fd_multi(void) { roundtrip(true, 64, 1000, 0, 0); }
static void test_fd_large_escape(void) { roundtrip(true, 64, 65000, 8, 0); }
static void test_fd_small_dl(void) { roundtrip(true, 20, 333, 0, 0); }

static void test_stmin_pacing(void) {
    setup(false, 8, 0, 10); /* 10 ms between CFs */
    uint8_t msg[50] = {0};
    isotp_send(&A, msg, 50, g_test_now); /* FF + 7 CF */
    pump(30000);
    TEST_ASSERT_EQUAL(0, rx_count); /* after 30 ms only ~3 CFs could have been sent */
    pump(100000);
    TEST_ASSERT_EQUAL(1, rx_count);
}

static void test_fc_timeout(void) {
    setup(false, 8, 0, 0);
    w_ba.drop_fc = true;
    uint8_t msg[20] = {0};
    isotp_send(&A, msg, 20, g_test_now);
    pump(1200000);
    TEST_ASSERT_EQUAL(ISOTP_ERR_TIMEOUT_BS, tx_status);
}

static void test_cf_timeout(void) {
    setup(false, 8, 0, 0);
    ca_frame_t ff = {.id = 0x7E0, .len = 8, .data = {0x10, 0x20, 1, 2, 3, 4, 5, 6}};
    isotp_on_frame(&B, &ff, g_test_now);
    pump(1200000);
    TEST_ASSERT_EQUAL(ISOTP_ERR_TIMEOUT_CR, rx_err);
    TEST_ASSERT_EQUAL(0, rx_count);
}

static void test_bad_sequence(void) {
    setup(false, 8, 0, 0);
    ca_frame_t ff = {.id = 0x7E0, .len = 8, .data = {0x10, 0x20, 1, 2, 3, 4, 5, 6}};
    ca_frame_t cf = {.id = 0x7E0, .len = 8, .data = {0x22}};
    isotp_on_frame(&B, &ff, g_test_now);
    isotp_on_frame(&B, &cf, g_test_now);
    TEST_ASSERT_EQUAL(ISOTP_ERR_SEQ, rx_err);
}

/* found by fuzz_isotp: a First Frame shorter than its header must be ignored */
static void test_malformed_first_frames_ignored(void) {
    setup(false, 8, 0, 0);
    ca_frame_t f1 = {.id = 0x7E0, .len = 1, .data = {0x1F, 0xFF}};
    ca_frame_t f2 = {.id = 0x7E0, .len = 2, .data = {0x10, 0xFF}};
    ca_frame_t f3 = {.id = 0x7E0, .len = 4, .data = {0x10, 0x00, 0x00, 0x00}};
    ca_frame_t f4 = {.id = 0x7E0, .len = 6, .data = {0x10, 0x00, 0x00, 0x00, 0x10, 0x00}};
    isotp_on_frame(&B, &f1, g_test_now);
    isotp_on_frame(&B, &f2, g_test_now);
    isotp_on_frame(&B, &f3, g_test_now);
    isotp_on_frame(&B, &f4, g_test_now);
    TEST_ASSERT_EQUAL(ISOTP_RX_IDLE, B.rx_state);
    TEST_ASSERT_EQUAL(0, rx_count);
}

static void test_overflow_fc(void) {
    setup(false, 8, 0, 0);
    B.rx_cap = 100;
    uint8_t msg[200] = {0};
    isotp_send(&A, msg, 200, g_test_now);
    pump(100000);
    TEST_ASSERT_EQUAL(ISOTP_ERR_OVERFLOW, tx_status);
    TEST_ASSERT_EQUAL(ISOTP_ERR_OVERFLOW, rx_err);
}

static void test_fc_wait(void) {
    setup(false, 8, 0, 0);
    w_ba.drop_fc = true;
    uint8_t msg[20] = {0};
    isotp_send(&A, msg, 20, g_test_now);
    ca_frame_t wait = {.id = 0x7E8, .len = 8, .data = {0x31, 0, 0}};
    for (int i = 0; i < 5; i++) {
        pump(800000);
        isotp_on_frame(&A, &wait, g_test_now);
    }
    TEST_ASSERT_EQUAL(1, tx_status); /* still waiting, extended by FC.WAIT */
    for (int i = 0; i < 6; i++) isotp_on_frame(&A, &wait, g_test_now);
    TEST_ASSERT_EQUAL(ISOTP_ERR_WFT, tx_status);
}

static void test_lower_layer_busy_retry(void) {
    setup(false, 8, 0, 0);
    w_ab.fail_next = true;
    uint8_t msg[3] = {1, 2, 3};
    TEST_ASSERT_EQUAL(CA_OK, isotp_send(&A, msg, 3, g_test_now));
    pump(10000);
    TEST_ASSERT_EQUAL(1, rx_count);
    TEST_ASSERT_EQUAL(ISOTP_OK, tx_status);
}

static void test_padding(void) {
    setup(false, 8, 0, 0);
    uint8_t msg[2] = {0x3E, 0x00};
    isotp_send(&A, msg, 2, g_test_now);
    TEST_ASSERT_EQUAL(8, w_ab.q[0].len);
    TEST_ASSERT_EQUAL_HEX8(0xCC, w_ab.q[0].data[7]);
}

/* ------------------------------------------------------------ parsers */
static void test_dtc_format(void) {
    char s[12];
    diag_dtc_format(0x0301, false, s);
    TEST_ASSERT_EQUAL_STRING("P0301", s);
    diag_dtc_format(0x4035, false, s);
    TEST_ASSERT_EQUAL_STRING("C0035", s);
    diag_dtc_format(0x9000, false, s);
    TEST_ASSERT_EQUAL_STRING("B1000", s);
    diag_dtc_format(0xC155, false, s);
    TEST_ASSERT_EQUAL_STRING("U0155", s);
    diag_dtc_format(0x900011, true, s);
    TEST_ASSERT_EQUAL_STRING("B1000-11", s);
}

static void test_ids(void) {
    TEST_ASSERT_EQUAL_HEX32(0x7E0, diag_req_for_resp(0x7E8, false));
    TEST_ASSERT_EQUAL_HEX32(0x18DA10F1, diag_req_for_resp(0x18DAF110, true));
    TEST_ASSERT_EQUAL_HEX32(0x18DAF128, diag_resp_for_req(0x18DA28F1, true));
    TEST_ASSERT_TRUE(diag_is_diag_id(0x7DF, false));
    TEST_ASSERT_FALSE(diag_is_diag_id(0x123, false));
    TEST_ASSERT_TRUE(diag_is_diag_id(0x18DB33F1, true));
}

static void test_pid_parse_multi(void) {
    uint8_t r[] = {0x41, 0x0C, 0x1A, 0xF8, 0x0D, 0x37, 0x05, 0x7B};
    uint32_t n;
    const uint8_t *p = diag_parse_pid(r, sizeof r, 0x0D, &n);
    TEST_ASSERT_NOT_NULL(p);
    TEST_ASSERT_EQUAL(1, n);
    TEST_ASSERT_EQUAL_HEX8(0x37, p[0]);
    p = diag_parse_pid(r, sizeof r, 0x05, &n);
    TEST_ASSERT_EQUAL_HEX8(0x7B, p[0]);
    TEST_ASSERT_NULL(diag_parse_pid(r, sizeof r, 0x10, &n));
}

/* ------------------------------------------------------------ RTN1 validation */
static uint32_t simple(uint8_t *img) {
    rb_t b;
    rb_init(&b);
    uint8_t q[] = {0x10, 0x03};
    rb_req_bytes(&b, 0x760, 0x768, q, 2);
    rb_u32op(&b, RTN_OP_WAIT, 10);
    return rb_build(&b, img, 0, RTN_SYS_ABS, "test", NULL);
}

static void test_rtn_valid(void) {
    static uint8_t img[4096];
    uint32_t n = simple(img);
    rtn_info_t in;
    TEST_ASSERT_EQUAL(CA_OK, rtn_validate(img, n, &in));
    char name[16];
    rtn_pool_str(img, &in, in.name_ref, name, sizeof name);
    TEST_ASSERT_EQUAL_STRING("test", name);
}

static void test_rtn_crc_and_truncation(void) {
    static uint8_t img[4096];
    uint32_t n = simple(img);
    rtn_info_t in;
    img[70] ^= 1;
    TEST_ASSERT_EQUAL(CA_ERR_CRC, rtn_validate(img, n, &in));
    img[70] ^= 1;
    for (uint32_t k = 0; k < n; k++) TEST_ASSERT_NOT_EQUAL(CA_OK, rtn_validate(img, k, &in));
}

static void test_rtn_bad_jump_rejected(void) {
    rb_t b;
    rb_init(&b);
    uint8_t o[2];
    ca_wr_u16le(o, 1); /* middle of an instruction */
    rb_u32op(&b, RTN_OP_WAIT, 1);
    rb_op(&b, RTN_OP_JUMP, o, 2);
    static uint8_t img[4096];
    uint32_t n = rb_build(&b, img, 0, 0, "x", NULL);
    rtn_info_t in;
    TEST_ASSERT_EQUAL(CA_ERR_INVALID, rtn_validate(img, n, &in));
}

static void test_rtn_jump_to_end_allowed(void) {
    rb_t b;
    rb_init(&b);
    rb_u32op(&b, RTN_OP_WAIT, 1);
    uint8_t o[2];
    ca_wr_u16le(o, (uint16_t)(rb_pc(&b) + 4)); /* == code length after this instruction */
    rb_op(&b, RTN_OP_JUMP, o, 2);
    static uint8_t img[4096];
    uint32_t n = rb_build(&b, img, 0, 0, "x", NULL);
    rtn_info_t in;
    TEST_ASSERT_EQUAL(CA_OK, rtn_validate(img, n, &in));
}

static void test_rtn_bad_ref_rejected(void) {
    rb_t b;
    rb_init(&b);
    rb_req(&b, 1, 2, 0, 0x7000, RTN_REF_NONE, 0, RTN_REF_NONE);
    static uint8_t img[4096];
    uint32_t n = rb_build(&b, img, 0, 0, "x", NULL);
    rtn_info_t in;
    TEST_ASSERT_EQUAL(CA_ERR_INVALID, rtn_validate(img, n, &in));
}

static void test_rtn_random_mutations_never_crash(void) {
    static uint8_t img[4096], m[4096];
    uint32_t n = simple(img);
    uint32_t seed = 1;
    rtn_info_t in;
    for (int i = 0; i < 20000; i++) {
        memcpy(m, img, n);
        for (int k = 0; k < 3; k++) {
            seed = seed * 1103515245u + 12345u;
            m[(seed >> 8) % n] = (uint8_t)(seed >> 16);
        }
        rtn_seal(m, n); /* valid CRC so the structural checks are exercised */
        (void)rtn_validate(m, n, &in);
    }
    TEST_PASS();
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_single_frame);
    RUN_TEST(test_multi_frame);
    RUN_TEST(test_max_classic);
    RUN_TEST(test_escape_length);
    RUN_TEST(test_block_size_and_stmin);
    RUN_TEST(test_stmin_us);
    RUN_TEST(test_fd_sf_escape);
    RUN_TEST(test_fd_multi);
    RUN_TEST(test_fd_large_escape);
    RUN_TEST(test_fd_small_dl);
    RUN_TEST(test_stmin_pacing);
    RUN_TEST(test_fc_timeout);
    RUN_TEST(test_cf_timeout);
    RUN_TEST(test_bad_sequence);
    RUN_TEST(test_malformed_first_frames_ignored);
    RUN_TEST(test_overflow_fc);
    RUN_TEST(test_fc_wait);
    RUN_TEST(test_lower_layer_busy_retry);
    RUN_TEST(test_padding);
    RUN_TEST(test_dtc_format);
    RUN_TEST(test_ids);
    RUN_TEST(test_pid_parse_multi);
    RUN_TEST(test_rtn_valid);
    RUN_TEST(test_rtn_crc_and_truncation);
    RUN_TEST(test_rtn_bad_jump_rejected);
    RUN_TEST(test_rtn_jump_to_end_allowed);
    RUN_TEST(test_rtn_bad_ref_rejected);
    RUN_TEST(test_rtn_random_mutations_never_crash);
    return UNITY_END();
}
