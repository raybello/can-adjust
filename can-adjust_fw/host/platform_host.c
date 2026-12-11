/* Host (POSIX) implementation of the platform hooks used by ca_core. */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#if defined(__APPLE__)
#include <stdlib.h> /* arc4random_buf */
#else
#include <sys/random.h>
#endif

#include "ca/common.h"

uint64_t ca_platform_now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static const char *lvl(int l) {
    switch (l) {
    case CA_LOG_ERROR: return "E";
    case CA_LOG_WARN: return "W";
    case CA_LOG_INFO: return "I";
    case CA_LOG_DEBUG: return "D";
    default: return "V";
    }
}

static int s_quiet = -1;

void ca_platform_log(int level, const char *tag, const char *msg) {
    if (s_quiet < 0) s_quiet = getenv("CA_QUIET") != NULL;
    if (s_quiet && level > CA_LOG_WARN) return;
    fprintf(stderr, "%s (%llu) %s: %s\n", lvl(level), (unsigned long long)(ca_now_us() / 1000u), tag, msg);
}

void *ca_big_alloc(size_t n) { return calloc(1, n); }
void ca_big_free(void *p) { free(p); }

struct ca_mutex {
    pthread_mutex_t m;
};

ca_mutex_t *ca_mutex_create(void) {
    ca_mutex_t *m = calloc(1, sizeof *m);
    if (!m) return NULL;
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&m->m, &a);
    pthread_mutexattr_destroy(&a);
    return m;
}

void ca_mutex_destroy(ca_mutex_t *m) {
    pthread_mutex_destroy(&m->m);
    free(m);
}

void ca_mutex_lock(ca_mutex_t *m) { pthread_mutex_lock(&m->m); }
void ca_mutex_unlock(ca_mutex_t *m) { pthread_mutex_unlock(&m->m); }

void ca_random(void *buf, size_t n) {
#if defined(__APPLE__)
    arc4random_buf(buf, n);
#else
    uint8_t *p = buf;
    while (n) {
        ssize_t r = getrandom(p, n, 0);
        if (r <= 0) abort();
        p += r;
        n -= (size_t)r;
    }
#endif
}

static bool s_can2_term = true; /* H1/Q1: default-on 120 ohm CAN2 termination on boot */

void ca_hal_set_can2_term(bool enable) { s_can2_term = enable; }
bool ca_hal_get_can2_term(void) { return s_can2_term; }
