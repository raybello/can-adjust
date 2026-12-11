/*
 * RTN1 routine image + bytecode VM ("smart replay").
 *
 * Image layout (little-endian):
 *   0  "RTN1"            4
 *   4  u16 version (1)   6  u16 header size (64)
 *   8  u32 flags (RTN_FLAG_*)
 *   12 u8 uuid[16]
 *   28 u8 system (RTN_SYS_*)   29 u8 bus   30 u16 max_runtime_s (0 = 600)
 *   32 u32 code_off  36 u32 code_len  40 u32 pool_off  44 u32 pool_len
 *   48 u16 name_ref  50 u16 vin_ref (0xFFFF = any)  52 u16 n_vars  54 u16 rsv
 *   56 u32 rsv       60 u32 crc32 (IEEE, over the whole image with this field = 0)
 * Code: instructions [u8 op][u8 operand_len][operands...]; jump targets are
 * byte offsets into the code section. Pool: blobs [u16 len][bytes].
 * The format is produced by @canadjust/core (TypeScript) and documented in
 * docs/ROUTINES.md; both sides share fixtures in test/fixtures/.
 */
#pragma once
#include "ca/common.h"
#include "ca/diag.h"

#define RTN_MAGIC "RTN1"
#define RTN_VERSION 1
#define RTN_HDR_SIZE 64
#define RTN_MAX_IMAGE (64 * 1024)
#define RTN_VARS 8
#define RTN_VAR_SIZE 32
#define RTN_REF_NONE 0xFFFF

enum {
    RTN_FLAG_SECURITY_ACCESS = 1u << 0, /* contains 0x27: cannot be replayed verbatim */
    RTN_FLAG_MODIFIES_VEHICLE = 1u << 1,
    RTN_FLAG_REQUIRE_STATIONARY = 1u << 2,
    RTN_FLAG_REQUIRE_ENGINE_OFF = 1u << 3,
    RTN_FLAG_REQUIRE_ENGINE_ON = 1u << 4,
};

enum { RTN_SYS_ECU = 0, RTN_SYS_TCM, RTN_SYS_ABS, RTN_SYS_BCM, RTN_SYS_TPMS, RTN_SYS_HVAC, RTN_SYS_PDU, RTN_SYS_BODY, RTN_SYS_OTHER };

enum {
    RTN_OP_SEND_RAW = 0x01,
    RTN_OP_REQ = 0x02,
    RTN_OP_WAIT = 0x03,
    RTN_OP_TP_START = 0x04,
    RTN_OP_TP_STOP = 0x05,
    RTN_OP_PROMPT = 0x06,
    RTN_OP_CAPTURE = 0x07,
    RTN_OP_JUMP = 0x08,
    RTN_OP_JUMP_IF = 0x09,
    RTN_OP_SET = 0x0A,
    RTN_OP_ADD = 0x0B,
    RTN_OP_PROGRESS = 0x0C,
    RTN_OP_RESULT = 0x0D,
    RTN_OP_EXPECT = 0x0E,
    RTN_OP_REPLAY = 0x0F,
    RTN_OP_CLEANUP = 0x10,
    RTN_OP_SECURITY_GATE = 0x11,
};

/* REQ flags */
enum {
    RTN_REQ_EXT = 1u << 0,
    RTN_REQ_FUNCTIONAL = 1u << 1,
    RTN_REQ_TEMPLATE = 1u << 2,
    RTN_REQ_ALLOW_NRC = 1u << 3, /* negative response does not fail the step */
    RTN_REQ_ANY = 1u << 4,       /* skip the positive-response SID check */
};

typedef enum {
    RTN_ST_IDLE = 0,
    RTN_ST_RUNNING,
    RTN_ST_PROMPT,
    RTN_ST_DONE,
    RTN_ST_FAILED,
    RTN_ST_ABORTED,
} rtn_state_t;

typedef enum {
    RTN_RES_OK = 0,
    RTN_RES_FAILED = 1,
    RTN_RES_ABORTED = 2,
    RTN_RES_SECURITY = 3,
    RTN_RES_PRECONDITION = 4,
    RTN_RES_TIMEOUT = 5,
    RTN_RES_NRC = 6,
    RTN_RES_INVALID = 7,
} rtn_result_t;

typedef struct {
    uint32_t flags;
    uint8_t uuid[16];
    uint8_t system, bus;
    uint16_t max_runtime_s;
    uint32_t code_off, code_len, pool_off, pool_len;
    uint16_t name_ref, vin_ref, n_vars;
} rtn_info_t;

/* Validate an image; fills info. Every instruction, jump target and pool reference is checked. */
int rtn_validate(const uint8_t *img, uint32_t len, rtn_info_t *info);
/* Read a pool string/blob; returns pointer and length, or NULL. */
const uint8_t *rtn_pool(const uint8_t *img, const rtn_info_t *info, uint16_t ref, uint16_t *len);
/* Copy a pool string as NUL-terminated text. */
void rtn_pool_str(const uint8_t *img, const rtn_info_t *info, uint16_t ref, char *out, size_t cap);
/* Compute and store the CRC (used by tests / tooling). */
void rtn_seal(uint8_t *img, uint32_t len);

typedef struct {
    rtn_state_t state;
    uint32_t step;       /* code offset of the current instruction */
    uint8_t progress;    /* 0..100 */
    char text[128];
    char choices[4][24];
    uint8_t n_choices;
    rtn_result_t result;
    uint8_t nrc;
} rtn_event_t;

typedef struct rtn_vm {
    diag_client_t *dc;
    int (*send_raw)(void *ctx, const ca_frame_t *f);
    void (*on_event)(void *ctx, const rtn_event_t *ev);
    void *ctx;
    bool vin_check; /* refuse when header VIN pattern does not match vin[] */
    char vin[18];

    uint8_t *img;
    uint32_t img_len;
    rtn_info_t info;
    rtn_state_t state;
    uint32_t pc;
    int phase; /* 0 preconditions, 1 program, 2 cleanup */
    int pre_step;
    bool pre_recheck;       /* live precondition check in flight during phase 1 */
    uint64_t next_pre_check; /* next live precondition check timestamp (us) */
    bool waiting_diag, waiting_time, waiting_input, req_done;
    uint64_t wake_at, deadline, started;
    int diag_status;
    uint8_t vars[RTN_VARS][RTN_VAR_SIZE];
    uint8_t var_len[RTN_VARS];
    uint8_t last_rsp[512];
    uint32_t last_len;
    uint8_t prompt_var;
    /* REQ in flight */
    uint16_t req_expect, req_fail;
    uint8_t req_flags;
    /* replay */
    const uint8_t *rp;
    uint32_t rp_len, rp_off;
    /* cleanup */
    struct {
        uint32_t tx, rx;
        bool ext;
    } cleanup[4];
    int n_cleanup;
    rtn_result_t result;
    uint8_t nrc;
    uint8_t progress;
    char text[128];
    uint32_t steps_executed;
} rtn_vm_t;

void rtn_vm_init(rtn_vm_t *vm, diag_client_t *dc);
int rtn_vm_start(rtn_vm_t *vm, const uint8_t *img, uint32_t len, uint64_t now);
uint64_t rtn_vm_poll(rtn_vm_t *vm, uint64_t now);
void rtn_vm_on_diag_done(rtn_vm_t *vm, int status);
int rtn_vm_input(rtn_vm_t *vm, uint32_t choice);
void rtn_vm_abort(rtn_vm_t *vm);
void rtn_vm_abort_reason(rtn_vm_t *vm, const char *reason);
bool rtn_vm_active(const rtn_vm_t *vm);
void rtn_vm_free(rtn_vm_t *vm);
const char *rtn_result_str(rtn_result_t r);
