#pragma once
#include <stdio.h>

#include "ca/service.h"

#ifndef CA_FW_VERSION
#define CA_FW_VERSION "0.1.0-host"
#endif

typedef struct {
    ca_platform_t plat;
    char dir[256];
    char fs[280];
    FILE *ota_f;
    int ota_committed;
    int reboots;
} host_platform_t;

void host_platform_init(host_platform_t *h, const char *dir, const char *variant);
