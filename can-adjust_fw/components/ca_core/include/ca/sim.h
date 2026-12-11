/*
 * Simulation world used by the `devkit-sim`, `pcb-sim` and `host` builds and
 * by tests: two virtual CAN segments (vehicle, tool), one MCP2518FD emulator
 * per segment (the device's controllers), a simulated vehicle (ECUs +
 * background traffic) and a simulated scan tool running scripted sessions.
 */
#pragma once
#include "ca/common.h"
#include "ca/isotp.h"
#include "ca/mcp2518fd_emu.h"
#include "ca/vbus.h"

/* ------------------------------------------------------------ software node */
#define SWNODE_QUEUE 64
typedef struct swnode {
    vbus_node_t node;
    ca_frame_t q[SWNODE_QUEUE];
    int head, count;
    uint8_t attempts;
    uint8_t max_attempts; /* 0 = unlimited */
    void (*on_rx)(struct swnode *n, const ca_frame_t *f, uint64_t t);
    void (*on_tx)(struct swnode *n, const ca_frame_t *f, uint64_t t, bool ok);
    void *owner;
    uint64_t now;
    uint32_t tx_ok, tx_fail, rx_count;
} swnode_t;

void swnode_init(swnode_t *n, vbus_t *bus, const char *name, void *owner);
int swnode_send(swnode_t *n, const ca_frame_t *f); /* ts = n->now */

/* ------------------------------------------------------------ vehicle */
typedef struct sim_vehicle sim_vehicle_t;
typedef struct {
    bool ext29;          /* 29-bit diagnostic addressing */
    bool fd;             /* CAN FD broadcast + ISO-TP FD on the engine ECU */
    bool driving;        /* drive-cycle model */
    bool abs_fault;      /* ABS DTC + warning */
    bool broadcast;      /* background traffic */
    uint32_t nominal_bps, data_bps;
    bool sgw;            /* security gateway blocks non-OBD UDS access with NRC 0x33 */
} sim_vehicle_cfg_t;

sim_vehicle_t *sim_vehicle_create(vbus_t *bus, const sim_vehicle_cfg_t *cfg);
void sim_vehicle_destroy(sim_vehicle_t *v);
void sim_vehicle_step(sim_vehicle_t *v, uint64_t now);
/* "key=value;..." state used by integration tests and the dev panel */
int sim_vehicle_state(const sim_vehicle_t *v, char *buf, size_t cap);
const char *sim_vehicle_vin(const sim_vehicle_t *v);

/* ------------------------------------------------------------ scan tool */
typedef struct sim_tool sim_tool_t;
typedef enum {
    SIM_TOOL_NONE = 0,
    SIM_TOOL_READ_DTCS,
    SIM_TOOL_CLEAR_DTCS,
    SIM_TOOL_BRAKE_BLEED,
    SIM_TOOL_EPB_SERVICE,
    SIM_TOOL_OIL_RESET,
} sim_tool_script_t;

sim_tool_t *sim_tool_create(vbus_t *bus, uint32_t nominal_bps, uint32_t data_bps, bool ext29);
void sim_tool_destroy(sim_tool_t *t);
void sim_tool_start(sim_tool_t *t, sim_tool_script_t s, uint64_t at_us);
void sim_tool_step(sim_tool_t *t, uint64_t now);
bool sim_tool_done(const sim_tool_t *t);
int sim_tool_result(const sim_tool_t *t); /* 0 ok, <0 failed step */
const char *sim_tool_script_name(sim_tool_script_t s);

/* EPB seed/key algorithm shared by the simulated ECU and the simulated tool. */
uint32_t sim_epb_key(uint32_t seed);

/* ------------------------------------------------------------ world */
typedef struct {
    const char *name;
    const char *desc;
    sim_vehicle_cfg_t veh;
    bool tool_present;
    sim_tool_script_t tool_script;
    uint32_t tool_start_ms;
    uint32_t vehicle_error_permille;
    bool vehicle_silent;
} sim_scenario_t;

const sim_scenario_t *sim_scenario_find(const char *name);
const sim_scenario_t *sim_scenario_list(size_t *count);

typedef struct sim_world {
    vbus_t bus[CA_BUS_COUNT];
    mcp_emu_t emu[CA_BUS_COUNT];
    sim_vehicle_t *vehicle;
    sim_tool_t *tool;
    sim_scenario_t scenario;
    uint64_t now;
    ca_mutex_t *mu;
    mcp_emu_pin_fn pin_cb;
    void *pin_ctx;
} sim_world_t;

int sim_world_init(sim_world_t *w, const char *scenario, uint64_t now);
void sim_world_deinit(sim_world_t *w);
int sim_world_set_scenario(sim_world_t *w, const char *scenario);
void sim_world_set_pin_cb(sim_world_t *w, mcp_emu_pin_fn fn, void *ctx); /* ctx receives pin | bus<<1 */
void sim_world_advance(sim_world_t *w, uint64_t now);
/* SPI entry for the device's controller on `bus` (thread-safe). */
int sim_world_spi(sim_world_t *w, int bus, const uint8_t *tx, uint8_t *rx, size_t n);
void sim_world_tool_start(sim_world_t *w, sim_tool_script_t s, uint32_t delay_ms);
int sim_world_status(sim_world_t *w, char *buf, size_t cap);
int sim_world_fault(sim_world_t *w, const char *fault); /* "busoff:vehicle", "noack:tool", "errors:vehicle:300", "clear" */
