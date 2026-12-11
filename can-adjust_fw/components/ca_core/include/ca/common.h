/*
 * can-adjust — common types, error codes, logging and small utilities.
 * Portable C11: builds for ESP-IDF and for the host (macOS/Linux).
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ errors */
typedef enum {
    CA_OK = 0,
    CA_ERR = -1,
    CA_ERR_INVALID = -2,
    CA_ERR_STATE = -3,
    CA_ERR_BUSY = -4,
    CA_ERR_NOT_FOUND = -5,
    CA_ERR_NO_SPACE = -6,
    CA_ERR_AUTH = -7,
    CA_ERR_NOT_PAIRING = -8,
    CA_ERR_TIMEOUT = -9,
    CA_ERR_UNSUPPORTED = -10,
    CA_ERR_BUS = -11,
    CA_ERR_NRC = -12,
    CA_ERR_IO = -13,
    CA_ERR_AGAIN = -14,
    CA_ERR_CRC = -15,
} ca_err_t;

const char *ca_err_str(int err);

/* ------------------------------------------------------------------ frames */
typedef enum { CA_BUS_VEHICLE = 0, CA_BUS_TOOL = 1, CA_BUS_COUNT = 2 } ca_bus_t;

enum {
    CA_F_EXT = 1u << 0,     /* 29-bit identifier */
    CA_F_RTR = 1u << 1,     /* remote frame (classic only) */
    CA_F_FDF = 1u << 2,     /* CAN FD frame */
    CA_F_BRS = 1u << 3,     /* bit-rate switch */
    CA_F_ESI = 1u << 4,     /* error state indicator */
    CA_F_TX = 1u << 5,      /* originated by this device */
    CA_F_BLOCKED = 1u << 6, /* received but blocked by a bridge rule */
};

#define CA_MAX_DATA 64

typedef struct {
    uint64_t ts_us; /* device monotonic microseconds */
    uint32_t id;    /* 11- or 29-bit */
    uint8_t bus;    /* ca_bus_t */
    uint8_t flags;  /* CA_F_* */
    uint8_t len;    /* payload bytes 0..64 (decoded DLC) */
    uint8_t rsv;
    uint8_t data[CA_MAX_DATA];
} ca_frame_t;

/* CAN FD DLC <-> length */
uint8_t ca_dlc_to_len(uint8_t dlc);
uint8_t ca_len_to_dlc(uint8_t len);          /* rounds up to the next valid FD length */
uint8_t ca_fd_round_len(uint8_t len);        /* next valid FD payload length >= len */
static inline bool ca_frame_is_ext(const ca_frame_t *f) { return (f->flags & CA_F_EXT) != 0; }

/* Approximate on-wire duration of a frame in microseconds (includes ~stuffing). */
uint32_t ca_frame_duration_us(const ca_frame_t *f, uint32_t nominal_bps, uint32_t data_bps);

/* ------------------------------------------------------------------- clock */
typedef uint64_t (*ca_clock_fn)(void *ctx);
void ca_clock_set(ca_clock_fn fn, void *ctx); /* NULL restores the platform clock */
uint64_t ca_now_us(void);
uint64_t ca_platform_now_us(void); /* provided by platform layer */

/* --------------------------------------------------------------------- log */
typedef enum { CA_LOG_ERROR = 1, CA_LOG_WARN, CA_LOG_INFO, CA_LOG_DEBUG, CA_LOG_VERBOSE } ca_log_level_t;
typedef void (*ca_log_sink_fn)(int level, const char *tag, const char *msg, void *ctx);
void ca_log_set_level(int level);
int ca_log_get_level(void);
void ca_log_add_sink(ca_log_sink_fn fn, void *ctx);
void ca_log_remove_sink(ca_log_sink_fn fn, void *ctx);
void ca_log_write(int level, const char *tag, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
void ca_platform_log(int level, const char *tag, const char *msg); /* provided by platform */

#define CA_LOGE(tag, ...) ca_log_write(CA_LOG_ERROR, tag, __VA_ARGS__)
#define CA_LOGW(tag, ...) ca_log_write(CA_LOG_WARN, tag, __VA_ARGS__)
#define CA_LOGI(tag, ...) ca_log_write(CA_LOG_INFO, tag, __VA_ARGS__)
#define CA_LOGD(tag, ...) ca_log_write(CA_LOG_DEBUG, tag, __VA_ARGS__)

/* ------------------------------------------------------------------- bytes */
static inline void ca_wr_u16le(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static inline void ca_wr_u32le(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static inline void ca_wr_u64le(uint8_t *p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static inline uint16_t ca_rd_u16le(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static inline uint32_t ca_rd_u32le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static inline uint64_t ca_rd_u64le(const uint8_t *p) {
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--) v = (v << 8) | p[i];
    return v;
}
static inline uint32_t ca_rd_u32be(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

uint16_t ca_crc16_ccitt(const uint8_t *d, size_t n, uint16_t seed); /* poly 0x1021 */
uint16_t ca_crc16_mcp(const uint8_t *d, size_t n, uint16_t seed);   /* poly 0x8005, MSB-first */
uint32_t ca_crc32(const uint8_t *d, size_t n);                      /* IEEE 802.3 */

/* COBS encode/decode. Returns output length or <0. Output never contains 0x00. */
int ca_cobs_encode(const uint8_t *in, size_t n, uint8_t *out, size_t cap);
int ca_cobs_decode(const uint8_t *in, size_t n, uint8_t *out, size_t cap);

#define CA_ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define CA_MIN(a, b) ((a) < (b) ? (a) : (b))
#define CA_MAX(a, b) ((a) > (b) ? (a) : (b))

/* ------------------------------------------------------------------- memory */
/* Large buffers: PSRAM on device, malloc on host. */
void *ca_big_alloc(size_t n);
void ca_big_free(void *p);

/* ------------------------------------------------------------------- osal */
typedef struct ca_mutex ca_mutex_t;
ca_mutex_t *ca_mutex_create(void);
void ca_mutex_destroy(ca_mutex_t *m);
void ca_mutex_lock(ca_mutex_t *m);
void ca_mutex_unlock(ca_mutex_t *m);

/* Random bytes (hardware RNG on device, OS RNG on host). */
void ca_random(void *buf, size_t n);

/* -------------------------------------------------------------------- HAL */
/* Switchable 120 ohm CAN2 (scan-tool side) termination (default ON at boot). */
void ca_hal_set_can2_term(bool enable);
bool ca_hal_get_can2_term(void);

#ifdef __cplusplus
}
#endif
