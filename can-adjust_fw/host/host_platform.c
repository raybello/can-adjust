/*
 * Host implementation of ca_platform_t: key/value store and routines in a
 * data directory, simulated Wi-Fi, OTA written to a file and verified like on
 * the device. Used by the simulator executable and by service tests.
 */
#include "host_platform.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "ca/secure.h"
#include "mbedtls/sha256.h"

#define TAG "host"

static void path_kv(host_platform_t *h, const char *key, char *out, size_t cap) {
    snprintf(out, cap, "%s/kv/%s.bin", h->dir, key);
}

static int kv_get(void *ctx, const char *key, void *buf, size_t *len) {
    host_platform_t *h = ctx;
    char p[300];
    path_kv(h, key, p, sizeof p);
    FILE *f = fopen(p, "rb");
    if (!f) return CA_ERR_NOT_FOUND;
    size_t n = fread(buf, 1, *len, f);
    fclose(f);
    *len = n;
    return CA_OK;
}

static int kv_set(void *ctx, const char *key, const void *buf, size_t len) {
    host_platform_t *h = ctx;
    char p[300];
    path_kv(h, key, p, sizeof p);
    FILE *f = fopen(p, "wb");
    if (!f) return CA_ERR_IO;
    fwrite(buf, 1, len, f);
    fclose(f);
    return CA_OK;
}

static int kv_erase_all(void *ctx) {
    host_platform_t *h = ctx;
    char d[300];
    snprintf(d, sizeof d, "%s/kv", h->dir);
    DIR *dir = opendir(d);
    struct dirent *e;
    while (dir && (e = readdir(dir))) {
        if (e->d_name[0] == '.') continue;
        char p[600];
        snprintf(p, sizeof p, "%s/%s", d, e->d_name);
        remove(p);
    }
    if (dir) closedir(dir);
    return CA_OK;
}

/* Wi-Fi: the simulator is always "online" on the loopback network. Stored
 * networks are kept in the kv store; on the device they live in encrypted NVS. */
typedef struct {
    int n;
    ca_wifi_net_t nets[5];
} wifi_db_t;

static void wifi_load(host_platform_t *h, wifi_db_t *db) {
    size_t n = sizeof *db;
    if (kv_get(h, "wifi_nets", db, &n) || n != sizeof *db) memset(db, 0, sizeof *db);
}

static int wifi_scan(void *ctx, ca_wifi_net_t *out, int max) {
    (void)ctx;
    static const ca_wifi_net_t k[] = {{"HomeNetwork", -48, true, 0}, {"Garage-AP", -63, true, 0}, {"iPhone Hotspot", -70, true, 0}};
    int n = CA_MIN(max, (int)CA_ARRAY_SIZE(k));
    memcpy(out, k, sizeof(ca_wifi_net_t) * (size_t)n);
    return n;
}

static int wifi_add(void *ctx, const char *ssid, const char *psk, uint8_t prio) {
    host_platform_t *h = ctx;
    (void)psk; /* the simulator never stores the passphrase */
    wifi_db_t db;
    wifi_load(h, &db);
    int slot = -1;
    for (int i = 0; i < db.n; i++)
        if (!strcmp(db.nets[i].ssid, ssid)) slot = i;
    if (slot < 0) {
        if (db.n >= 5) return CA_ERR_NO_SPACE;
        slot = db.n++;
    }
    snprintf(db.nets[slot].ssid, sizeof db.nets[slot].ssid, "%s", ssid);
    db.nets[slot].priority = prio;
    db.nets[slot].secure = psk && psk[0];
    CA_LOGI(TAG, "wifi network '%s' stored (priority %u)", ssid, prio);
    return kv_set(h, "wifi_nets", &db, sizeof db);
}

static int wifi_forget(void *ctx, const char *ssid) {
    host_platform_t *h = ctx;
    wifi_db_t db;
    wifi_load(h, &db);
    for (int i = 0; i < db.n; i++) {
        if (strcmp(db.nets[i].ssid, ssid)) continue;
        memmove(&db.nets[i], &db.nets[i + 1], sizeof(ca_wifi_net_t) * (size_t)(db.n - i - 1));
        db.n--;
        return kv_set(h, "wifi_nets", &db, sizeof db);
    }
    return CA_ERR_NOT_FOUND;
}

static int wifi_list(void *ctx, ca_wifi_net_t *out, int max) {
    wifi_db_t db;
    wifi_load(ctx, &db);
    int n = CA_MIN(max, db.n);
    memcpy(out, db.nets, sizeof(ca_wifi_net_t) * (size_t)n);
    return n;
}

static void wifi_status(void *ctx, ca_wifi_status_t *st) {
    (void)ctx;
    st->connected = true;
    snprintf(st->ip, sizeof st->ip, "127.0.0.1");
    snprintf(st->ssid, sizeof st->ssid, "host-loopback");
}

static int ota_begin(void *ctx, uint32_t size) {
    host_platform_t *h = ctx;
    if (size > 0x1B0000) return CA_ERR_NO_SPACE;
    char p[300];
    snprintf(p, sizeof p, "%s/ota_slot.bin", h->dir);
    if (h->ota_f) fclose(h->ota_f);
    h->ota_f = fopen(p, "wb");
    return h->ota_f ? CA_OK : CA_ERR_IO;
}

static int ota_write(void *ctx, uint32_t off, const uint8_t *d, uint32_t n) {
    host_platform_t *h = ctx;
    (void)off;
    return h->ota_f && fwrite(d, 1, n, h->ota_f) == n ? CA_OK : CA_ERR_IO;
}

static int ota_finish(void *ctx, bool commit) {
    host_platform_t *h = ctx;
    if (h->ota_f) fclose(h->ota_f);
    h->ota_f = NULL;
    char a[300], b[300];
    snprintf(a, sizeof a, "%s/ota_slot.bin", h->dir);
    snprintf(b, sizeof b, "%s/ota_next_boot.bin", h->dir);
    if (!commit) {
        remove(a);
        return CA_OK;
    }
    h->ota_committed++;
    return rename(a, b) ? CA_ERR_IO : CA_OK;
}

static void host_reboot(void *ctx, uint32_t ms) {
    host_platform_t *h = ctx;
    h->reboots++;
    CA_LOGW(TAG, "reboot requested in %u ms (simulator keeps running)", (unsigned)ms);
}

static void set_profile(void *ctx, ca_profile_t p) {
    (void)ctx;
    CA_LOGI(TAG, "profile -> %s", p == CA_PROFILE_BT_ONLY ? "Bluetooth-only" : "Connected");
}

static void storage_info(void *ctx, uint32_t *used, uint32_t *total) {
    (void)ctx;
    *used = 0;
    *total = 512 * 1024;
}

static void mk(const char *p) { mkdir(p, 0755); }

void host_platform_init(host_platform_t *h, const char *dir, const char *variant) {
    memset(h, 0, sizeof *h);
    snprintf(h->dir, sizeof h->dir, "%s", dir);
    snprintf(h->fs, sizeof h->fs, "%s/fs", dir);
    char p[300];
    mk(dir);
    snprintf(p, sizeof p, "%s/kv", dir);
    mk(p);
    mk(h->fs);
    ca_platform_t *pl = &h->plat;
    pl->fw_version = CA_FW_VERSION;
    pl->variant = variant;
    snprintf(pl->device_id, sizeof pl->device_id, "CA-SIM%04X", (unsigned)(getpid() & 0xFFFF));
    pl->fs_root = h->fs;
    pl->ctx = h;
    pl->kv_get = kv_get;
    pl->kv_set = kv_set;
    pl->kv_erase_all = kv_erase_all;
    pl->wifi_scan = wifi_scan;
    pl->wifi_add = wifi_add;
    pl->wifi_forget = wifi_forget;
    pl->wifi_list = wifi_list;
    pl->wifi_status = wifi_status;
    pl->set_profile = set_profile;
    pl->ota_begin = ota_begin;
    pl->ota_write = ota_write;
    pl->ota_finish = ota_finish;
    pl->reboot = host_reboot;
    pl->storage_info = storage_info;
}
