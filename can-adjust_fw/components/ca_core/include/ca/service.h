/*
 * Protocol service: one per device. Owns the links (BLE, WebSocket, serial),
 * their secure sessions and subscriptions, dispatches HostMsg requests to the
 * engine / platform, and streams frames, ID statistics, logs and events.
 *
 * Transports call svc_link_open/close and svc_on_record from their own task;
 * a service task calls svc_poll() every ~10 ms. All entry points take the
 * service lock.
 */
#pragma once
#include "ca/common.h"
#include "ca/engine.h"
#include "ca/secure.h"
#include "ca/sim.h"

#define SVC_MAX_LINKS 4
#define SVC_PROTOCOL_VERSION 1

typedef enum { CA_PROFILE_UNSET = 0, CA_PROFILE_CONNECTED = 1, CA_PROFILE_BT_ONLY = 2 } ca_profile_t;
typedef enum { CA_T_NONE = 0, CA_T_BLE = 1, CA_T_WS = 2, CA_T_SERIAL = 3 } ca_transport_t;

typedef struct {
    char ssid[33];
    int8_t rssi;
    bool secure;
    uint8_t priority;
} ca_wifi_net_t;

typedef struct {
    bool connected;
    char ip[16];
    char ssid[33];
} ca_wifi_status_t;

/* Platform services (device: NVS/LittleFS/esp_wifi/esp_ota; host: files/stubs). */
typedef struct {
    const char *fw_version;
    const char *variant;
    char device_id[20];
    const char *fs_root; /* directory for routines, e.g. "/lfs" or "./data" */
    void *ctx;
    /* key-value store; values are encrypted at rest on the device (NVS encryption) */
    int (*kv_get)(void *ctx, const char *key, void *buf, size_t *len);
    int (*kv_set)(void *ctx, const char *key, const void *buf, size_t len);
    int (*kv_erase_all)(void *ctx);
    /* connectivity */
    int (*wifi_scan)(void *ctx, ca_wifi_net_t *out, int max);
    int (*wifi_add)(void *ctx, const char *ssid, const char *psk, uint8_t priority);
    int (*wifi_forget)(void *ctx, const char *ssid);
    int (*wifi_list)(void *ctx, ca_wifi_net_t *out, int max);
    void (*wifi_status)(void *ctx, ca_wifi_status_t *st);
    void (*set_profile)(void *ctx, ca_profile_t p);
    /* firmware update */
    int (*ota_begin)(void *ctx, uint32_t size);
    int (*ota_write)(void *ctx, uint32_t offset, const uint8_t *d, uint32_t n);
    int (*ota_finish)(void *ctx, bool commit); /* commit=false aborts */
    /* download + verify (SHA-256 + ECDSA with ca_ota_pubkey_pem) + commit; runs asynchronously */
    int (*ota_pull)(void *ctx, const char *url, uint32_t size, const uint8_t sha256[32], const uint8_t *sig, size_t sig_len);
    /* system */
    void (*reboot)(void *ctx, uint32_t delay_ms);
    uint32_t (*heap_free)(void *ctx);
    uint32_t (*psram_free)(void *ctx);
    void (*storage_info)(void *ctx, uint32_t *used, uint32_t *total);
    void (*set_time)(void *ctx, uint64_t unix_ms);
} ca_platform_t;

typedef struct svc svc_t;
typedef struct svc_link svc_link_t;

/* Transport send: one complete record. Return CA_ERR_AGAIN when congested (record dropped). */
typedef int (*svc_send_fn)(void *tctx, const uint8_t *rec, size_t len);

svc_t *svc_create(engine_t *eng, const ca_platform_t *plat, sim_world_t *sim);
void svc_destroy(svc_t *s);
svc_link_t *svc_link_open(svc_t *s, ca_transport_t t, svc_send_fn send, void *tctx, uint32_t max_record);
void svc_link_close(svc_t *s, svc_link_t *l);
void svc_on_record(svc_t *s, svc_link_t *l, const uint8_t *rec, size_t len);
void svc_poll(svc_t *s, uint64_t now);

void svc_open_pairing(svc_t *s, uint32_t seconds); /* e.g. BOOT button held 3 s */
bool svc_pairing_open(svc_t *s);
int svc_clients_count(svc_t *s);
ca_profile_t svc_profile(svc_t *s);
/* OTA public key (PEM). Defaults to the compiled-in key. */
void svc_set_ota_pubkey(svc_t *s, const char *pem);
extern const char ca_ota_pubkey_pem[];
/* Human-readable one-line status for the console. */
int svc_status_line(svc_t *s, char *buf, size_t cap);
