/*
 * Bench vehicle (`sim-ecu`) bridge: forwards frames between `sim_vehicle_t`
 * (running on an internal virtual bus) and a physical MCP2518FD CAN controller.
 */
#include "ca/sim_ecu.h"

#define TAG "simecu"

static void bridge_on_rx(swnode_t *n, const ca_frame_t *f, uint64_t t) {
    (void)t;
    sim_ecu_t *se = n->owner;
    if (se->txq_count >= SIM_ECU_TXQ_CAP) {
        se->txq_dropped++;
        return;
    }
    int slot = (se->txq_head + se->txq_count) % SIM_ECU_TXQ_CAP;
    se->txq[slot] = *f;
    se->txq_count++;
}

static int apply_scenario(sim_ecu_t *se, const sim_scenario_t *sc, uint64_t now) {
    if (se->veh) {
        sim_vehicle_destroy(se->veh);
        se->veh = NULL;
    }
    se->txq_head = se->txq_count = 0;
    vbus_init(&se->vbus);
    swnode_init(&se->bridge, &se->vbus, "phys_bridge", se);
    se->bridge.on_rx = bridge_on_rx;
    se->bridge.node.nominal_bps = sc->veh.nominal_bps ? sc->veh.nominal_bps : 500000u;
    se->bridge.node.data_bps = sc->veh.data_bps ? sc->veh.data_bps : 2000000u;
    se->bridge.node.fd_capable = sc->veh.fd;
    se->bridge.node.peers_ack = true;
    se->bridge.node.online = true;

    se->veh = sim_vehicle_create(&se->vbus, &sc->veh);
    if (!se->veh) return CA_ERR_NO_SPACE;

    mcp_cfg_t mc = {
        .sysclk_hz = se->sysclk_hz,
        .nominal_bps = se->bridge.node.nominal_bps,
        .data_bps = sc->veh.fd ? se->bridge.node.data_bps : 0,
        .fd = sc->veh.fd,
        .op = MCP_OP_NORMAL,
    };
    int r = mcp_configure(&se->mcp, &mc);
    if (r != CA_OK) {
        sim_vehicle_destroy(se->veh);
        se->veh = NULL;
        return r;
    }
    se->scenario = *sc;
    se->now = now;
    se->last_status_us = now;
    CA_LOGI(TAG, "bench vehicle '%s' on CAN%u (%u%s bps, VIN=%s)", sc->name, (unsigned)(se->bus_idx + 1),
            (unsigned)mc.nominal_bps, mc.fd ? " FD" : "", sim_vehicle_vin(se->veh));
    return CA_OK;
}

int sim_ecu_init(sim_ecu_t *se, const mcp_spi_t *spi, uint8_t bus_idx, const char *scenario, uint32_t sysclk_hz,
                 uint64_t now) {
    if (!se || !spi || !spi->xfer) return CA_ERR_INVALID;
    memset(se, 0, sizeof *se);
    se->bus_idx = bus_idx;
    se->sysclk_hz = sysclk_hz ? sysclk_hz : 40000000u;
    const sim_scenario_t *sc = sim_scenario_find(scenario && *scenario ? scenario : "drive_cycle");
    if (!sc) return CA_ERR_NOT_FOUND;

    int r = mcp_init(&se->mcp, spi, bus_idx);
    if (r != CA_OK) return r;
    r = apply_scenario(se, sc, now);
    if (r != CA_OK) return r;
    se->ready = true;
    return CA_OK;
}

void sim_ecu_deinit(sim_ecu_t *se) {
    if (!se) return;
    if (se->veh) {
        sim_vehicle_destroy(se->veh);
        se->veh = NULL;
    }
    se->ready = false;
}

int sim_ecu_set_scenario(sim_ecu_t *se, const char *scenario, uint64_t now) {
    if (!se || !se->ready) return CA_ERR_STATE;
    const sim_scenario_t *sc = sim_scenario_find(scenario);
    if (!sc) return CA_ERR_NOT_FOUND;
    return apply_scenario(se, sc, now);
}

void sim_ecu_poll(sim_ecu_t *se, uint64_t now) {
    if (!se || !se->ready) return;
    if (now < se->now) now = se->now;
    se->now = now;

    /* 1. Drain physical CAN RX FIFO -> internal vbus -> vecu */
    ca_frame_t f;
    for (int i = 0; i < 32; i++) {
        int r = mcp_rx(&se->mcp, &f);
        if (r != 1) break;
        se->rx_from_bus++;
        se->bridge.now = now;
        (void)swnode_send(&se->bridge, &f);
    }

    /* 2. Drain TEF so it never overflows */
    ca_frame_t echo;
    while (mcp_tef(&se->mcp, &echo) == 1) {
    }

    /* 3. Advance internal vbus and step vecu */
    vbus_advance(&se->vbus, now);
    sim_vehicle_step(se->veh, now);
    vbus_advance(&se->vbus, now);

    /* 4. Flush vecu frames queued by bridge_on_rx onto physical CAN TXQ */
    while (se->txq_count > 0) {
        int r = mcp_tx(&se->mcp, &se->txq[se->txq_head]);
        if (r == CA_ERR_AGAIN) break;
        if (r == CA_OK) se->tx_to_bus++;
        se->txq_head = (se->txq_head + 1) % SIM_ECU_TXQ_CAP;
        se->txq_count--;
    }

    /* 5. Periodic controller status poll (every 50 ms) */
    if (now - se->last_status_us >= 50000u) {
        se->last_status_us = now;
        (void)mcp_poll_status(&se->mcp);
    }
}

const char *sim_ecu_vin(const sim_ecu_t *se) {
    return (se && se->veh) ? sim_vehicle_vin(se->veh) : "";
}

int sim_ecu_state(const sim_ecu_t *se, char *buf, size_t cap) {
    if (!se || !se->veh) return 0;
    return sim_vehicle_state(se->veh, buf, cap);
}
