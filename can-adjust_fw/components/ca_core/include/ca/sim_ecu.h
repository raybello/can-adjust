/*
 * Bench vehicle (`sim-ecu` build variant): bridges the simulated vehicle
 * (`sim_vehicle_t` / `vecu`) onto a physical MCP2518FD CAN channel so a second
 * can-adjust board or an ESP32-S3 devkit + MCP2518FD + transceiver can act as
 * a real-bus bench vehicle for hardware-in-the-loop testing (CADJ-29 / P3.3).
 */
#pragma once
#include "ca/common.h"
#include "ca/mcp2518fd.h"
#include "ca/sim.h"
#include "ca/vbus.h"

#define SIM_ECU_TXQ_CAP 64

typedef struct {
    vbus_t vbus;
    sim_vehicle_t *veh;
    swnode_t bridge;
    mcp_t mcp;
    sim_scenario_t scenario;
    ca_frame_t txq[SIM_ECU_TXQ_CAP];
    int txq_head, txq_count;
    uint64_t now;
    uint64_t last_status_us;
    uint32_t sysclk_hz;
    uint8_t bus_idx;
    /* Bridge counters */
    uint32_t rx_from_bus;
    uint32_t tx_to_bus;
    uint32_t txq_dropped;
    bool ready;
} sim_ecu_t;

/*
 * Initialise the bench vehicle bridge on a physical MCP2518FD SPI channel.
 * `scenario` is any scenario name from sim_scenario_find() (e.g. "idle",
 * "drive_cycle", "abs_fault", "fd_vehicle", "baud250"); NULL defaults to
 * "drive_cycle". `sysclk_hz == 0` defaults to 40 MHz.
 */
int sim_ecu_init(sim_ecu_t *se, const mcp_spi_t *spi, uint8_t bus_idx, const char *scenario, uint32_t sysclk_hz,
                 uint64_t now);
void sim_ecu_deinit(sim_ecu_t *se);
/* Switch active vehicle scenario and reconfigure the physical MCP2518FD. */
int sim_ecu_set_scenario(sim_ecu_t *se, const char *scenario, uint64_t now);
/* Poll physical CAN RX -> vecu -> physical CAN TX. Call every ~1 ms or on IRQ. */
void sim_ecu_poll(sim_ecu_t *se, uint64_t now);
const char *sim_ecu_vin(const sim_ecu_t *se);
int sim_ecu_state(const sim_ecu_t *se, char *buf, size_t cap);
