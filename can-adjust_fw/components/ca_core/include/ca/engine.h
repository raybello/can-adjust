/*
 * CAN engine: owns both MCP2518FD ports, the bridge + MITM rules, auto-baud,
 * per-ID statistics, the diagnostic client (scanner jobs, PID polling,
 * module discovery) and the routine VM.
 *
 * Threading: engine_poll() runs in one context (the real-time task on core 1
 * on the device). All other engine_* calls are made from the link side and
 * take the engine lock internally. Frames reach the link side through
 * lock-free rings; everything else through the event queue.
 */
#pragma once
#include "ca/common.h"
#include "ca/idstats.h"
#include "ca/mcp2518fd.h"
#include "ca/ring.h"
#include "ca/rtn.h"

typedef enum { ENG_MODE_IDLE = 0, ENG_MODE_PASS_THROUGH, ENG_MODE_LEARN, ENG_MODE_SCANNER, ENG_MODE_ROUTINE } eng_mode_t;

typedef struct {
    uint32_t nominal_bps, data_bps;
    bool fd;
    bool auto_baud;   /* run auto-baud at start-up and when the bus shows only errors */
    bool termination; /* CAN2 switchable termination (hardware rev >= 0.3) */
} eng_bus_cfg_t;

typedef enum { RULE_PASS = 0, RULE_BLOCK = 1 } eng_rule_action_t;
typedef enum { RULE_DIR_BOTH = 0, RULE_DIR_V2T = 1, RULE_DIR_T2V = 2 } eng_rule_dir_t;

typedef struct {
    uint32_t id;
    uint8_t dir;        /* eng_rule_dir_t */
    uint8_t action;     /* eng_rule_action_t */
    bool enabled;
    bool ext;
    uint32_t can_id, mask;
    bool match_payload;
    bool isotp_offset;  /* payload offset counts from the ISO-TP payload (0 = SID) */
    uint8_t payload_offset, payload_value, payload_mask;
    uint32_t hits;
} eng_rule_t;

#define ENG_MAX_RULES 64

typedef enum {
    ENG_EV_MODE = 1,
    ENG_EV_BUS,
    ENG_EV_JOB,
    ENG_EV_ROUTINE,
    ENG_EV_SIGNAL,
    ENG_EV_AUTOBAUD,
} eng_ev_type_t;

typedef enum {
    ENG_BUS_TOOL_DETECTED = 1,
    ENG_BUS_TOOL_GONE,
    ENG_BUS_OFF,
    ENG_BUS_RECOVERED,
    ENG_BUS_ERRORS,
    ENG_BUS_RATE_MISMATCH,
} eng_bus_event_t;

typedef enum { ENG_JOB_FUNC = 1, ENG_JOB_PHYS, ENG_JOB_SCAN } eng_job_type_t;

typedef struct {
    uint64_t token; /* opaque, echoed in the result event (link id + request id) */
    uint8_t type;   /* eng_job_type_t */
    bool ext;
    bool include_29bit; /* SCAN */
    uint32_t tx_id, rx_id;
    uint16_t timeout_ms;
    uint16_t len;
    uint8_t data[DIAG_MSG_MAX];
} eng_job_t;

/* Event header; a variable payload follows in the buffer passed to engine_next_event(). */
typedef struct {
    uint8_t type; /* eng_ev_type_t */
    uint8_t bus;
    uint8_t sub;  /* eng_bus_event_t / job type */
    uint8_t mode;
    int32_t status;
    uint64_t token;
    uint64_t ts_us;
    uint32_t nominal_bps, data_bps;
    bool fd;
    uint32_t payload_len;
    rtn_event_t rtn;
} eng_evt_t;
/* ENG_EV_JOB / ENG_EV_SIGNAL payload: repeated { u32 rx_id, u16 len, u8 data[len] }
 * ENG_EV_JOB (SCAN) payload: repeated { u32 tx_id, u32 rx_id, u8 ext, u8 flags } */

typedef struct {
    mcp_spi_t spi[CA_BUS_COUNT];
    eng_bus_cfg_t bus[CA_BUS_COUNT];
    uint32_t sysclk_hz;
    bool auto_pass;            /* IDLE -> PASS_THROUGH when a scan tool talks */
    uint32_t frame_ring_pow2;  /* default 4096 */
    uint32_t learn_ring_pow2;  /* default 8192 */
} engine_cfg_t;

typedef struct {
    uint8_t mode;
    struct {
        eng_bus_cfg_t cfg;
        bool up, active, autobaud_running;
        uint8_t state, tec, rec;
        uint32_t rx_total, tx_total, errors, overflows, rx_fps, tx_fps, load_x10;
        uint32_t blocked_total;
    } bus[CA_BUS_COUNT];
    uint32_t lat_p99_us, lat_max_us, lat_count;
    bool tool_active;
    bool routine_active;
    uint32_t ids_tracked;
    uint32_t frame_ring_dropped, learn_ring_dropped;
} eng_status_t;

typedef struct engine engine_t;

int engine_create(engine_t **out, const engine_cfg_t *cfg);
void engine_destroy(engine_t *e);
uint64_t engine_poll(engine_t *e, uint64_t now);
void engine_notify_irq(engine_t *e, int bus); /* ISR safe */

int engine_set_mode(engine_t *e, eng_mode_t mode);
eng_mode_t engine_mode(engine_t *e);
int engine_set_bus_cfg(engine_t *e, int bus, const eng_bus_cfg_t *cfg);
int engine_get_bus_cfg(engine_t *e, int bus, eng_bus_cfg_t *cfg);
int engine_autobaud(engine_t *e, int bus, uint64_t token);
void engine_set_auto_pass(engine_t *e, bool on);

int engine_set_rules(engine_t *e, uint8_t default_action, const eng_rule_t *rules, int n);
int engine_get_rules(engine_t *e, uint8_t *default_action, eng_rule_t *rules, int max);

int engine_submit_job(engine_t *e, const eng_job_t *job);
int engine_pid_poll(engine_t *e, uint32_t tx_id, bool ext, const uint8_t *pids, int n, uint32_t interval_ms);
int engine_routine_start(engine_t *e, const uint8_t *img, uint32_t len, const char *vin, uint64_t token);
int engine_routine_input(engine_t *e, uint32_t choice);
int engine_routine_abort(engine_t *e);
int engine_routine_abort_reason(engine_t *e, const char *reason);
int engine_send(engine_t *e, int bus, const ca_frame_t *f);

void engine_status(engine_t *e, eng_status_t *st);
int engine_idstats_collect(engine_t *e, idstat_t *out, int max, bool full, uint32_t *cursor);
void engine_idstats_clear(engine_t *e);
ca_ring_t *engine_frames(engine_t *e);
ca_ring_t *engine_learn(engine_t *e);
/* Pops one event; returns payload length (>=0) or CA_ERR_NOT_FOUND when empty. */
int engine_next_event(engine_t *e, eng_evt_t *ev, uint8_t *payload, uint32_t cap);
const char *engine_mode_str(eng_mode_t m);
