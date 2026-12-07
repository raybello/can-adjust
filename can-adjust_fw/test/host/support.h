/* Shared helpers for host tests: deterministic virtual clock. */
#pragma once
#include "ca/common.h"
#include "unity.h"

extern uint64_t g_test_now;
void test_clock_install(uint64_t start_us);
void test_clock_uninstall(void);
