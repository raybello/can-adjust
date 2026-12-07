/*
 * Firmware update: push (app streams the image over BLE/Wi-Fi; the service
 * verifies SHA-256 + ECDSA before activating) and pull (device downloads from
 * the release URL over HTTPS, then verifies the same way). App rollback is
 * enabled: a new image must call ca_esp_ota_mark_valid() after its self-test.
 */
#include <string.h>

#include "ca/common.h"
#include "ca/secure.h"
#include "ca/service.h"
#include "ca_esp/ca_esp.h"
#include "esp_crt_bundle.h"
#include "esp_https_ota.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mbedtls/sha256.h"

#define TAG "ota"

static esp_ota_handle_t s_h;
static const esp_partition_t *s_part;
static ca_platform_t *s_plat;
static volatile bool s_busy;

bool ca_esp_ota_busy(void) { return s_busy; }

static int ota_begin(void *ctx, uint32_t size) {
    s_part = esp_ota_get_next_update_partition(NULL);
    if (!s_part || size > s_part->size) return CA_ERR_NO_SPACE;
    s_busy = true;
    /* Erase sector by sector while writing: erasing the whole image up front blocks the
     * calling transport task (BLE host) for seconds and can drop the connection. */
    return esp_ota_begin(s_part, OTA_WITH_SEQUENTIAL_WRITES, &s_h) == ESP_OK ? CA_OK : CA_ERR_IO;
}

static int ota_write(void *ctx, uint32_t off, const uint8_t *d, uint32_t n) {
    return esp_ota_write(s_h, d, n) == ESP_OK ? CA_OK : CA_ERR_IO;
}

static int ota_finish(void *ctx, bool commit) {
    s_busy = false;
    if (!commit) {
        esp_ota_abort(s_h);
        return CA_OK;
    }
    if (esp_ota_end(s_h) != ESP_OK) return CA_ERR_INVALID; /* image header / checksum invalid */
    return esp_ota_set_boot_partition(s_part) == ESP_OK ? CA_OK : CA_ERR_IO;
}

typedef struct {
    char url[257];
    uint32_t size;
    uint8_t sha[32];
    uint8_t sig[72];
    size_t sig_len;
} pull_t;

static void pull_task(void *arg) {
    pull_t *p = arg;
    /* GitHub release assets redirect to a signed CDN URL with a very long Location
     * header: the 512-byte defaults overflow ("HTTP_CLIENT: Out of buffer"). */
    esp_http_client_config_t hc = {.url = p->url,
                                   .crt_bundle_attach = esp_crt_bundle_attach,
                                   .timeout_ms = 30000,
                                   .keep_alive_enable = true,
                                   .buffer_size = 4096,
                                   .buffer_size_tx = 4096,
                                   .max_redirection_count = 5};
    esp_https_ota_config_t oc = {.http_config = &hc};
    esp_https_ota_handle_t h = NULL;
    esp_err_t e = esp_https_ota_begin(&oc, &h);
    if (e == ESP_OK) {
        do {
            e = esp_https_ota_perform(h);
        } while (e == ESP_ERR_HTTPS_OTA_IN_PROGRESS);
    }
    bool ok = false;
    if (e == ESP_OK && esp_https_ota_is_complete_data_received(h)) {
        /* verify what was written before activating it */
        const esp_partition_t *part = esp_ota_get_next_update_partition(NULL);
        int len = esp_https_ota_get_image_len_read(h);
        uint8_t sha[32], *buf = malloc(4096);
        mbedtls_sha256_context c;
        mbedtls_sha256_init(&c);
        mbedtls_sha256_starts(&c, 0);
        for (int off = 0; buf && off < len; off += 4096) {
            int n = CA_MIN(4096, len - off);
            esp_partition_read(part, (size_t)off, buf, (size_t)n);
            mbedtls_sha256_update(&c, buf, (size_t)n);
        }
        mbedtls_sha256_finish(&c, sha);
        mbedtls_sha256_free(&c);
        free(buf);
        ok = (uint32_t)len == p->size && !memcmp(sha, p->sha, 32) &&
             sec_ecdsa_p256_verify(ca_ota_pubkey_pem, sha, p->sig, p->sig_len) == CA_OK;
        if (!ok) CA_LOGE(TAG, "downloaded image failed verification");
    } else {
        CA_LOGE(TAG, "download failed: %s", esp_err_to_name(e));
    }
    if (ok && esp_https_ota_finish(h) == ESP_OK) {
        CA_LOGI(TAG, "update verified and activated - rebooting");
        vTaskDelay(pdMS_TO_TICKS(1000));
        esp_restart();
    } else if (h) {
        esp_https_ota_abort(h);
    }
    free(p);
    vTaskDelete(NULL);
}

static int ota_pull(void *ctx, const char *url, uint32_t size, const uint8_t sha[32], const uint8_t *sig, size_t sig_len) {
    if (strncmp(url, "https://", 8) || sig_len > 72 || !sig_len) return CA_ERR_INVALID;
    pull_t *p = calloc(1, sizeof *p);
    if (!p) return CA_ERR_NO_SPACE;
    snprintf(p->url, sizeof p->url, "%s", url);
    p->size = size;
    memcpy(p->sha, sha, 32);
    memcpy(p->sig, sig, sig_len);
    p->sig_len = sig_len;
    if (xTaskCreatePinnedToCore(pull_task, "ota_pull", 8192, p, 4, NULL, 0) != pdPASS) {
        free(p);
        return CA_ERR_NO_SPACE;
    }
    CA_LOGI(TAG, "downloading %s", url);
    return CA_OK;
}

void ca_esp_ota_bind(ca_platform_t *p) {
    s_plat = p;
    p->ota_begin = ota_begin;
    p->ota_write = ota_write;
    p->ota_finish = ota_finish;
    p->ota_pull = ota_pull;
}

void ca_esp_ota_mark_valid(void) {
    const esp_partition_t *run = esp_ota_get_running_partition();
    esp_ota_img_states_t st;
    if (esp_ota_get_state_partition(run, &st) == ESP_OK && st == ESP_OTA_IMG_PENDING_VERIFY) {
        esp_ota_mark_app_valid_cancel_rollback();
        CA_LOGI(TAG, "new firmware passed self-test: rollback cancelled");
    }
}

const char *ca_esp_running_partition(void) {
    const esp_partition_t *p = esp_ota_get_running_partition();
    return p ? p->label : "?";
}
