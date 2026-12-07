/* ESP32-S3 platform layer for can-adjust. */
#pragma once
#include "ca/engine.h"
#include "ca/service.h"
#include "ca/sim.h"

#define CA_FS_ROOT "/lfs"

/* platform.c */
void ca_esp_platform_init(ca_platform_t *p, const char *fw_version, const char *variant);
void ca_esp_set_engine_task(void *task_handle);

/* storage.c */
int ca_esp_storage_mount(void);
void ca_esp_storage_info(void *ctx, uint32_t *used, uint32_t *total);

/* hal_spi.c: real MCP2518FD bus (PCB) */
int ca_esp_spi_init(mcp_spi_t out[CA_BUS_COUNT]);
int ca_esp_int_init(engine_t **eng);
void ca_esp_set_termination(bool on);

/* ble.c */
int ca_esp_ble_start(svc_t *svc, const char *name);
void ca_esp_ble_info(char *buf, size_t cap);

/* wifi.c */
/* Fills the Wi-Fi hooks of p: call before svc_create() (the service copies the platform). */
int ca_esp_wifi_init(svc_t *svc, ca_platform_t *p, const char *hostname, uint16_t port);
void ca_esp_wifi_attach(svc_t *svc);
void ca_esp_wifi_profile(ca_profile_t prof);

/* serial.c */
int ca_esp_serial_start(svc_t *svc, engine_t *eng, sim_world_t *sim);

/* ota.c */
void ca_esp_ota_bind(ca_platform_t *p);
void ca_esp_ota_mark_valid(void);
/* true while an image is being received: Wi-Fi reconnect scans are deferred (they starve BLE) */
bool ca_esp_ota_busy(void);
const char *ca_esp_running_partition(void);
