/*
 * Diagnostic client (tester side) over ISO-TP: physical requests with
 * response-pending (NRC 0x78) handling, functional OBD requests collecting
 * multi-frame answers from every responder, tester-present keep-alive.
 * Plus OBD-II (SAE J1979) / UDS (ISO 14229) request builders and parsers.
 */
#pragma once
#include "ca/common.h"
#include "ca/isotp.h"

#define DIAG_MAX_RESP 8
#define DIAG_RESP_BUF 8192
#define DIAG_MSG_MAX 4095

typedef struct {
    uint32_t rx_id;
    uint32_t len;
    uint32_t off; /* into diag_client_t.resp_buf */
} diag_resp_t;

typedef enum { DIAG_IDLE = 0, DIAG_WAIT_PHYS, DIAG_COLLECT_FUNC } diag_state_t;

struct diag_client;
typedef void (*diag_done_fn)(void *ctx, struct diag_client *c, int status);
typedef int (*diag_send_fn)(void *ctx, const ca_frame_t *f);

typedef struct diag_client {
    diag_send_fn send;
    void *send_ctx;
    diag_done_fn done;
    void *done_ctx;
    /* link configuration applied to new requests */
    bool fd;
    uint8_t pad;
    uint16_t p2_ms, p2star_ms, func_window_ms;

    diag_state_t state;
    bool ext;
    uint32_t tx_id, rx_id, func_id;
    isotp_link_t phys;
    isotp_link_t resp_links[DIAG_MAX_RESP];
    uint32_t resp_link_ids[DIAG_MAX_RESP];
    int nlinks;
    uint8_t *tx_buf, *rx_bufs; /* rx_bufs: DIAG_MAX_RESP+1 buffers of DIAG_MSG_MAX */
    uint64_t deadline;
    uint64_t now;
    int pending_count; /* NRC 0x78 seen */

    diag_resp_t resp[DIAG_MAX_RESP];
    int nresp;
    uint8_t *resp_buf;
    uint32_t resp_used;

    /* tester present */
    bool tp_on, tp_suppress, tp_ext;
    uint32_t tp_id;
    uint32_t tp_interval_ms;
    uint64_t tp_next;
} diag_client_t;

int diag_client_init(diag_client_t *c, diag_send_fn send, void *ctx);
void diag_client_deinit(diag_client_t *c);
int diag_request_phys(diag_client_t *c, uint32_t tx_id, uint32_t rx_id, bool ext, const uint8_t *req, uint32_t len);
int diag_request_func(diag_client_t *c, bool ext, const uint8_t *req, uint32_t len);
void diag_abort(diag_client_t *c);
void diag_on_frame(diag_client_t *c, const ca_frame_t *f);
uint64_t diag_poll(diag_client_t *c, uint64_t now);
bool diag_busy(const diag_client_t *c);
void diag_tester_present(diag_client_t *c, bool on, uint32_t id, bool ext, uint32_t interval_ms, bool suppress);
const uint8_t *diag_resp_data(const diag_client_t *c, int i, uint32_t *len, uint32_t *rx_id);
/* Physical request id paired with a response id (0x7E8->0x7E0, 18DAF1xx->18DAxxF1, 0x768->0x760). */
uint32_t diag_req_for_resp(uint32_t rx_id, bool ext);
uint32_t diag_resp_for_req(uint32_t tx_id, bool ext);
bool diag_is_diag_id(uint32_t id, bool ext);

/* ---------------------------------------------------------------- parsers */
typedef struct {
    uint32_t code;   /* OBD: 16-bit (e.g. 0x0301 = P0301); UDS: 24-bit */
    uint8_t status;  /* UDS status byte; OBD: 0 */
    uint32_t ecu;    /* responder id */
} diag_dtc_t;

/* "P0301", "C0035", "B1000-11" (UDS with failure-type byte) */
void diag_dtc_format(uint32_t code, bool uds, char out[12]);
/* OBD 43/47/4A response -> DTCs. Returns count. */
int diag_parse_obd_dtcs(const uint8_t *rsp, uint32_t len, uint32_t ecu, diag_dtc_t *out, int max);
/* UDS 59 02 response -> DTCs. Returns count. */
int diag_parse_uds_dtcs(const uint8_t *rsp, uint32_t len, uint32_t ecu, diag_dtc_t *out, int max);
/* 49 02 01 + 17 chars -> VIN. Returns CA_OK when valid. */
int diag_parse_vin(const uint8_t *rsp, uint32_t len, char vin[18]);
/* 62 F1 90 + 17 chars -> VIN. */
int diag_parse_uds_vin(const uint8_t *rsp, uint32_t len, char vin[18]);
/* 41 pid A B ... -> pointer to data bytes for pid, n bytes. Supports multi-PID responses. */
int diag_obd_pid_bytes(uint8_t pid);
const uint8_t *diag_parse_pid(const uint8_t *rsp, uint32_t len, uint8_t pid, uint32_t *n);
/* Human-readable NRC */
const char *diag_nrc_str(uint8_t nrc);
