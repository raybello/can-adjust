#include <stdio.h>
#include <stdlib.h>

#include "ca/sim.h"
#include "sim_internal.h"

#define TAG "sim"
#ifndef CA_SIM_STEP_US
#ifdef ESP_PLATFORM
#define CA_SIM_STEP_US 250 /* device: coarser steps keep the simulator to a fraction of one core */
#else
#define CA_SIM_STEP_US 50
#endif
#endif
#define STEP_US CA_SIM_STEP_US
#ifdef ESP_PLATFORM
#define MAX_BACKLOG_US 20000u
#else
#define MAX_BACKLOG_US 1000000u
#endif

#define VEH(ext, fd_, drv, absf, nb, db) {ext, fd_, drv, absf, true, nb, db, false}
#define VEH_SGW(ext, fd_, drv, absf, nb, db) {ext, fd_, drv, absf, true, nb, db, true}

static const sim_scenario_t k_scenarios[] = {
    {"idle", "Parked car, engine idling, no scan tool", VEH(false, false, false, false, 500000, 0), false, 0, 0, 0, false},
    {"drive_cycle", "Car driving (speed/RPM vary), no scan tool", VEH(false, false, true, false, 500000, 0), false, 0, 0, 0, false},
    {"abs_fault", "ABS wheel-speed fault stored, MIL on", VEH(false, false, false, true, 500000, 0), false, 0, 0, 0, false},
    {"tool_read_dtcs", "Scan tool reads VIN, readiness and DTCs", VEH(false, false, false, true, 500000, 0), true, SIM_TOOL_READ_DTCS, 1000, 0, false},
    {"tool_clear_dtcs", "Scan tool clears DTCs", VEH(false, false, false, true, 500000, 0), true, SIM_TOOL_CLEAR_DTCS, 1000, 0, false},
    {"tool_brake_bleed", "Scan tool runs the ABS brake-bleed procedure", VEH(false, false, false, false, 500000, 0), true, SIM_TOOL_BRAKE_BLEED, 1000, 0, false},
    {"tool_epb_service", "Scan tool puts the parking brake in service mode (needs 0x27)", VEH(false, false, false, false, 500000, 0), true, SIM_TOOL_EPB_SERVICE, 1000, 0, false},
    {"tool_oil_reset", "Scan tool resets the oil-life monitor", VEH(false, false, false, false, 500000, 0), true, SIM_TOOL_OIL_RESET, 1000, 0, false},
    {"tool_idle", "Scan tool connected but idle", VEH(false, false, false, false, 500000, 0), true, SIM_TOOL_NONE, 0, 0, false},
    {"fd_vehicle", "CAN FD vehicle 500k/2M, FD broadcast + ISO-TP FD engine", VEH(false, true, true, false, 500000, 2000000), false, 0, 0, 0, false},
    {"ext29", "29-bit diagnostic addressing (18DAxxF1)", VEH(true, false, false, false, 500000, 0), false, 0, 0, 0, false},
    {"baud250", "Vehicle bus at 250 kbit/s", VEH(false, false, false, false, 250000, 0), false, 0, 0, 0, false},
    {"bus_errors", "Noisy vehicle bus (30% frames corrupted)", VEH(false, false, false, false, 500000, 0), false, 0, 0, 300, false},
    {"sgw", "Security gateway (SGW) blocks non-OBD UDS access (NRC 0x33)", VEH_SGW(false, false, false, false, 500000, 0), false, 0, 0, 0, false},
    {"silent", "No traffic on either bus", VEH(false, false, false, false, 500000, 0), false, 0, 0, 0, true},
};

const sim_scenario_t *sim_scenario_list(size_t *count) {
    *count = CA_ARRAY_SIZE(k_scenarios);
    return k_scenarios;
}

const sim_scenario_t *sim_scenario_find(const char *name) {
    for (size_t i = 0; i < CA_ARRAY_SIZE(k_scenarios); i++)
        if (!strcmp(k_scenarios[i].name, name)) return &k_scenarios[i];
    return NULL;
}

static void pin_tramp0(void *ctx, int pin, bool lvl) {
    sim_world_t *w = ctx;
    if (w->pin_cb) w->pin_cb(w->pin_ctx, pin | (0 << 1), lvl);
}

static void pin_tramp1(void *ctx, int pin, bool lvl) {
    sim_world_t *w = ctx;
    if (w->pin_cb) w->pin_cb(w->pin_ctx, pin | (1 << 1), lvl);
}

static void teardown_actors(sim_world_t *w) {
    if (w->vehicle) sim_vehicle_destroy(w->vehicle);
    if (w->tool) sim_tool_destroy(w->tool);
    w->vehicle = NULL;
    w->tool = NULL;
}

static int apply(sim_world_t *w, const sim_scenario_t *s) {
    teardown_actors(w);
    w->scenario = *s;
    for (int b = 0; b < CA_BUS_COUNT; b++) {
        w->bus[b].fault_no_ack = false;
        w->bus[b].fault_error_permille = 0;
    }
    w->bus[CA_BUS_VEHICLE].fault_error_permille = s->vehicle_error_permille;
    if (!s->vehicle_silent) {
        w->vehicle = sim_vehicle_create(&w->bus[CA_BUS_VEHICLE], &s->veh);
        if (!w->vehicle) return CA_ERR_NO_SPACE;
    }
    if (s->tool_present) {
        w->tool = sim_tool_create(&w->bus[CA_BUS_TOOL], s->veh.nominal_bps, s->veh.data_bps, s->veh.ext29);
        if (!w->tool) return CA_ERR_NO_SPACE;
        if (s->tool_script != SIM_TOOL_NONE)
            sim_tool_start(w->tool, s->tool_script, w->now + (uint64_t)s->tool_start_ms * 1000u);
    }
    CA_LOGI(TAG, "scenario '%s': %s", s->name, s->desc);
    return CA_OK;
}

int sim_world_init(sim_world_t *w, const char *scenario, uint64_t now) {
    memset(w, 0, sizeof *w);
    w->now = now;
    w->mu = ca_mutex_create();
    for (int b = 0; b < CA_BUS_COUNT; b++) {
        vbus_init(&w->bus[b]);
        w->bus[b].idle_since = now;
        mcp_emu_init(&w->emu[b], &w->bus[b], b == CA_BUS_VEHICLE ? "dev-can1" : "dev-can2", 40000000);
        mcp_emu_set_time(&w->emu[b], now);
    }
    mcp_emu_set_pin_cb(&w->emu[0], pin_tramp0, w);
    mcp_emu_set_pin_cb(&w->emu[1], pin_tramp1, w);
    const sim_scenario_t *s = sim_scenario_find(scenario ? scenario : "idle");
    if (!s) return CA_ERR_NOT_FOUND;
    return apply(w, s);
}

void sim_world_deinit(sim_world_t *w) {
    teardown_actors(w);
    if (w->mu) ca_mutex_destroy(w->mu);
    w->mu = NULL;
}

int sim_world_set_scenario(sim_world_t *w, const char *name) {
    const sim_scenario_t *s = sim_scenario_find(name);
    if (!s) return CA_ERR_NOT_FOUND;
    ca_mutex_lock(w->mu);
    int r = apply(w, s);
    ca_mutex_unlock(w->mu);
    return r;
}

void sim_world_set_pin_cb(sim_world_t *w, mcp_emu_pin_fn fn, void *ctx) {
    w->pin_cb = fn;
    w->pin_ctx = ctx;
}

void sim_world_advance(sim_world_t *w, uint64_t now) {
    ca_mutex_lock(w->mu);
    if (now > w->now + MAX_BACKLOG_US) w->now = now - MAX_BACKLOG_US; /* drop backlog instead of spinning */
    while (w->now < now) {
        uint64_t t = CA_MIN(w->now + STEP_US, now);
        w->now = t;
        if (w->vehicle) sim_vehicle_step(w->vehicle, t);
        if (w->tool) sim_tool_step(w->tool, t);
        for (int b = 0; b < CA_BUS_COUNT; b++) {
            mcp_emu_set_time(&w->emu[b], t);
            vbus_advance(&w->bus[b], t);
            mcp_emu_service(&w->emu[b]);
        }
    }
    ca_mutex_unlock(w->mu);
}

int sim_world_spi(sim_world_t *w, int bus, const uint8_t *tx, uint8_t *rx, size_t n) {
    ca_mutex_lock(w->mu);
    mcp_emu_set_time(&w->emu[bus], w->now);
    int r = mcp_emu_spi(&w->emu[bus], tx, rx, n);
    ca_mutex_unlock(w->mu);
    return r;
}

void sim_world_tool_start(sim_world_t *w, sim_tool_script_t s, uint32_t delay_ms) {
    ca_mutex_lock(w->mu);
    if (!w->tool) {
        w->tool = sim_tool_create(&w->bus[CA_BUS_TOOL], w->scenario.veh.nominal_bps, w->scenario.veh.data_bps,
                                  w->scenario.veh.ext29);
        w->scenario.tool_present = true;
    }
    if (w->tool) sim_tool_start(w->tool, s, w->now + (uint64_t)delay_ms * 1000u);
    ca_mutex_unlock(w->mu);
}

int sim_world_status(sim_world_t *w, char *buf, size_t cap) {
    ca_mutex_lock(w->mu);
    int n = snprintf(buf, cap, "scenario=%s;tool=%s;tool_done=%d;tool_result=%d;", w->scenario.name,
                     w->tool ? "present" : "absent", w->tool ? sim_tool_done(w->tool) : 1,
                     w->tool ? sim_tool_result(w->tool) : 0);
    if (w->vehicle && n >= 0 && (size_t)n < cap) n += sim_vehicle_state(w->vehicle, buf + n, cap - (size_t)n);
    ca_mutex_unlock(w->mu);
    return n;
}

int sim_world_fault(sim_world_t *w, const char *f) {
    int r = CA_OK;
    ca_mutex_lock(w->mu);
    int bus = strstr(f, ":tool") ? CA_BUS_TOOL : CA_BUS_VEHICLE;
    if (!strcmp(f, "clear")) {
        for (int b = 0; b < CA_BUS_COUNT; b++) {
            w->bus[b].fault_no_ack = false;
            w->bus[b].fault_error_permille = w->scenario.vehicle_error_permille * (b == CA_BUS_VEHICLE);
        }
    } else if (!strncmp(f, "noack", 5)) {
        w->bus[bus].fault_no_ack = true;
    } else if (!strncmp(f, "errors", 6)) {
        const char *p = strrchr(f, ':');
        w->bus[bus].fault_error_permille = p ? (uint32_t)atoi(p + 1) : 300;
    } else if (!strncmp(f, "spicrc", 6)) {
        w->emu[bus].fault_corrupt_next_read = true;
    } else if (!strcmp(f, "tool_unplug")) {
        if (w->tool) sim_tool_destroy(w->tool);
        w->tool = NULL;
        w->scenario.tool_present = false;
    } else {
        r = CA_ERR_INVALID;
    }
    ca_mutex_unlock(w->mu);
    return r;
}
