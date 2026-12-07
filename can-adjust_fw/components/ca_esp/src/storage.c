/* LittleFS on the "storage" partition: per-vehicle routine images under /lfs/veh/<VIN>/. */
#include "ca/common.h"
#include "ca_esp/ca_esp.h"
#include "esp_littlefs.h"

#define TAG "storage"

int ca_esp_storage_mount(void) {
    esp_vfs_littlefs_conf_t c = {
        .base_path = CA_FS_ROOT,
        .partition_label = "storage",
        .format_if_mount_failed = true,
        .dont_mount = false,
    };
    esp_err_t e = esp_vfs_littlefs_register(&c);
    if (e != ESP_OK) {
        CA_LOGE(TAG, "LittleFS mount failed: %s", esp_err_to_name(e));
        return CA_ERR_IO;
    }
    size_t total = 0, used = 0;
    esp_littlefs_info("storage", &total, &used);
    CA_LOGI(TAG, "LittleFS mounted at %s: %u / %u bytes used", CA_FS_ROOT, (unsigned)used, (unsigned)total);
    return CA_OK;
}

void ca_esp_storage_info(void *ctx, uint32_t *used, uint32_t *total) {
    size_t t = 0, u = 0;
    esp_littlefs_info("storage", &t, &u);
    *used = (uint32_t)u;
    *total = (uint32_t)t;
}
