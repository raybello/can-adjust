#pragma once
#include "ca/sim.h"

enum { SIM_ECU_ENGINE = 0, SIM_ECU_TRANS, SIM_ECU_ABS, SIM_ECU_EPB, SIM_ECU_BCM, SIM_ECU_SRS, SIM_ECU_COUNT };

void sim_ecu_addr(int kind, bool ext29, uint32_t *req, uint32_t *resp);
uint32_t sim_func_addr(bool ext29);
const char *sim_ecu_name(int kind);
