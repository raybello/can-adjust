#include "support.h"

uint64_t g_test_now;

static uint64_t clk(void *ctx) {
    (void)ctx;
    return g_test_now;
}

void test_clock_install(uint64_t start_us) {
    g_test_now = start_us;
    ca_clock_set(clk, NULL);
}

void test_clock_uninstall(void) { ca_clock_set(NULL, NULL); }

#include <stdio.h>
__attribute__((constructor)) static void unbuffer(void) { setvbuf(stdout, NULL, _IONBF, 0); }
