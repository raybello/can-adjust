/*
 * ISO 15765-2 (ISO-TP) transport: classic CAN and CAN FD, including the
 * 2016 escape sequences (SF > 7 bytes on FD, FF length > 4095 bytes).
 * One link = one (tx_id, rx_id) pair, full duplex, poll driven.
 */
#pragma once
#include "ca/common.h"

typedef struct {
    uint32_t tx_id, rx_id;
    bool ext;           /* 29-bit ids */
    bool fd;            /* transmit CAN FD frames */
    bool brs;           /* bit-rate switch on FD frames */
    uint8_t tx_dl;      /* 8 (classic) or 12..64 (FD) */
    bool padding;       /* pad frames to full length */
    uint8_t pad_byte;   /* default 0xCC */
    uint8_t bs;         /* block size we advertise when receiving */
    uint8_t stmin;      /* STmin we advertise (raw encoding) */
    uint16_t n_bs_ms;   /* wait-for-FC timeout */
    uint16_t n_cr_ms;   /* wait-for-CF timeout */
    uint8_t wft_max;    /* max FC.WAIT frames accepted */
    bool listen;        /* passive: never sends FC (bridge monitor) */
} isotp_cfg_t;

typedef enum { ISOTP_IDLE = 0, ISOTP_TX_SF, ISOTP_TX_WAIT_FC, ISOTP_TX_CF } isotp_tx_state_t;
typedef enum { ISOTP_RX_IDLE = 0, ISOTP_RX_CF } isotp_rx_state_t;

enum {
    ISOTP_OK = 0,
    ISOTP_ERR_TIMEOUT_BS = -100,
    ISOTP_ERR_TIMEOUT_CR = -101,
    ISOTP_ERR_SEQ = -102,
    ISOTP_ERR_OVERFLOW = -103,
    ISOTP_ERR_WFT = -104,
    ISOTP_ERR_BUSY = -105,
};

struct isotp_link;
typedef int (*isotp_send_fn)(void *ctx, const ca_frame_t *f);
typedef void (*isotp_rx_fn)(void *ctx, struct isotp_link *l, const uint8_t *data, uint32_t len);
typedef void (*isotp_done_fn)(void *ctx, struct isotp_link *l, int status);
typedef void (*isotp_ff_fn)(void *ctx, struct isotp_link *l, uint32_t total_len);

typedef struct isotp_link {
    isotp_cfg_t cfg;
    isotp_send_fn send;
    isotp_rx_fn on_rx;
    isotp_done_fn on_tx_done; /* optional */
    isotp_done_fn on_rx_error; /* optional */
    isotp_ff_fn on_rx_ff;     /* optional: first frame seen */
    void *ctx;

    uint8_t *tx_buf, *rx_buf;
    uint32_t tx_cap, rx_cap;

    /* tx */
    isotp_tx_state_t tx_state;
    uint32_t tx_len, tx_off;
    uint8_t tx_sn, tx_bs, tx_bs_left, tx_wft;
    uint32_t tx_stmin_us;
    uint64_t tx_next_us, tx_deadline_us;
    bool tx_has_pending;
    ca_frame_t tx_pending;

    /* rx */
    isotp_rx_state_t rx_state;
    uint32_t rx_len, rx_off;
    uint8_t rx_sn, rx_bs_count;
    uint64_t rx_deadline_us;
} isotp_link_t;

void isotp_cfg_default(isotp_cfg_t *c, uint32_t tx_id, uint32_t rx_id, bool ext);
void isotp_init(isotp_link_t *l, const isotp_cfg_t *cfg, uint8_t *tx_buf, uint32_t tx_cap, uint8_t *rx_buf,
                uint32_t rx_cap);
int isotp_send(isotp_link_t *l, const uint8_t *data, uint32_t len, uint64_t now);
/* Feed a received frame. Frames whose id == rx_id carry data; FC frames for our
 * transmissions also arrive on rx_id. Returns true when consumed. */
bool isotp_on_frame(isotp_link_t *l, const ca_frame_t *f, uint64_t now);
/* Drive timers/pacing. Returns the next deadline (UINT64_MAX when idle). */
uint64_t isotp_poll(isotp_link_t *l, uint64_t now);
void isotp_reset(isotp_link_t *l);
bool isotp_busy(const isotp_link_t *l);

uint32_t isotp_stmin_to_us(uint8_t st);
