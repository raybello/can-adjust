/* ESP-IDF implementations of the ca_core platform hooks + NVS key/value store. */
#include <stdio.h>
#include <string.h>
#include <sys/time.h>

#include "ca/common.h"
#include "ca_esp/ca_esp.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"

uint64_t ca_platform_now_us(void) { return (uint64_t)esp_timer_get_time(); }

void ca_platform_log(int level, const char *tag, const char *msg) {
    esp_log_level_t l = level == CA_LOG_ERROR ? ESP_LOG_ERROR
                        : level == CA_LOG_WARN ? ESP_LOG_WARN
                        : level == CA_LOG_INFO ? ESP_LOG_INFO
                        : level == CA_LOG_DEBUG ? ESP_LOG_DEBUG
                                                : ESP_LOG_VERBOSE;
    ESP_LOG_LEVEL(l, tag, "%s", msg);
}

void *ca_big_alloc(size_t n) {
    void *p = heap_caps_calloc(1, n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) p = heap_caps_calloc(1, n, MALLOC_CAP_8BIT);
    return p;
}

void ca_big_free(void *p) { heap_caps_free(p); }

struct ca_mutex {
    SemaphoreHandle_t h;
    StaticSemaphore_t buf;
};

ca_mutex_t *ca_mutex_create(void) {
    ca_mutex_t *m = heap_caps_calloc(1, sizeof *m, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!m) return NULL;
    m->h = xSemaphoreCreateRecursiveMutexStatic(&m->buf);
    return m;
}

void ca_mutex_destroy(ca_mutex_t *m) {
    if (!m) return;
    vSemaphoreDelete(m->h);
    heap_caps_free(m);
}

void ca_mutex_lock(ca_mutex_t *m) { xSemaphoreTakeRecursive(m->h, portMAX_DELAY); }
void ca_mutex_unlock(ca_mutex_t *m) { xSemaphoreGiveRecursive(m->h); }
void ca_random(void *buf, size_t n) { esp_fill_random(buf, n); }

/* ---------------------------------------------------------------- NVS kv */
#define NS "ca"

static int kv_get(void *ctx, const char *key, void *buf, size_t *len) {
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) return CA_ERR_NOT_FOUND;
    esp_err_t e = nvs_get_blob(h, key, buf, len);
    nvs_close(h);
    return e == ESP_OK ? CA_OK : CA_ERR_NOT_FOUND;
}

static int kv_set(void *ctx, const char *key, const void *buf, size_t len) {
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) return CA_ERR_IO;
    esp_err_t e = nvs_set_blob(h, key, buf, len);
    if (e == ESP_OK) e = nvs_commit(h);
    nvs_close(h);
    return e == ESP_OK ? CA_OK : CA_ERR_IO;
}

static int kv_erase_all(void *ctx) {
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) return CA_ERR_IO;
    nvs_erase_all(h);
    nvs_commit(h);
    nvs_close(h);
    if (nvs_open("wifi_cred", NVS_READWRITE, &h) == ESP_OK) {
        nvs_erase_all(h);
        nvs_commit(h);
        nvs_close(h);
    }
    return CA_OK;
}

static uint32_t heap_free(void *ctx) { return (uint32_t)heap_caps_get_free_size(MALLOC_CAP_INTERNAL); }
static uint32_t psram_free(void *ctx) { return (uint32_t)heap_caps_get_free_size(MALLOC_CAP_SPIRAM); }

static void reboot_cb(void *arg) { esp_restart(); }

static void reboot(void *ctx, uint32_t ms) {
    static esp_timer_handle_t t;
    if (!t) {
        esp_timer_create_args_t a = {.callback = reboot_cb, .name = "reboot"};
        esp_timer_create(&a, &t);
    }
    esp_timer_start_once(t, (uint64_t)ms * 1000u);
}

static void set_time(void *ctx, uint64_t unix_ms) {
    struct timeval tv = {.tv_sec = (time_t)(unix_ms / 1000), .tv_usec = (suseconds_t)((unix_ms % 1000) * 1000)};
    settimeofday(&tv, NULL);
}

static void set_profile(void *ctx, ca_profile_t p) { ca_esp_wifi_profile(p); }

void ca_esp_platform_init(ca_platform_t *p, const char *fw_version, const char *variant) {
    memset(p, 0, sizeof *p);
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(p->device_id, sizeof p->device_id, "CA-%02X%02X%02X", mac[3], mac[4], mac[5]);
    p->fw_version = fw_version;
    p->variant = variant;
    p->fs_root = CA_FS_ROOT;
    p->kv_get = kv_get;
    p->kv_set = kv_set;
    p->kv_erase_all = kv_erase_all;
    p->heap_free = heap_free;
    p->psram_free = psram_free;
    p->reboot = reboot;
    p->set_time = set_time;
    p->set_profile = set_profile;
    p->storage_info = ca_esp_storage_info;
    ca_esp_ota_bind(p);
}
