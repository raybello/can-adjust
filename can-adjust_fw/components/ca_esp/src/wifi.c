/*
 * Wi-Fi connection manager + WebSocket transport + mDNS.
 *
 * Policy (Connected profile): when networks are configured, scan and join the
 * highest-priority visible one; on failure or loss retry with exponential
 * backoff (30 s .. 10 min). BLE stays up the whole time as discovery and
 * fallback channel. Bluetooth-only profile: the Wi-Fi radio is never started.
 * Credentials live in the "wifi_cred" NVS namespace (NVS encryption).
 */
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "ca/common.h"
#include "ca_esp/ca_esp.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mdns.h"
#include "nvs.h"

#define TAG "wifi"
#define MAX_NETS 5
#define WS_MAX 4

typedef struct {
    char ssid[33];
    char psk[65];
    uint8_t prio;
} cred_t;

typedef struct {
    uint32_t n;
    cred_t nets[MAX_NETS];
} creds_t;

typedef struct {
    bool used;
    int fd;
    svc_link_t *link;
} wsc_t;

static svc_t *s_svc;
static ca_profile_t s_profile;
static bool s_started, s_connected, s_connecting, s_scanning;
static char s_ip[16], s_ssid[33], s_host[32];
static uint16_t s_port;
static uint64_t s_next_try;
static uint32_t s_backoff_s = 30;
static httpd_handle_t s_httpd;
static wsc_t s_ws[WS_MAX];
static SemaphoreHandle_t s_mu;

/* ---------------------------------------------------------------- credentials */
static void creds_load(creds_t *c) {
    memset(c, 0, sizeof *c);
    nvs_handle_t h;
    if (nvs_open("wifi_cred", NVS_READONLY, &h) != ESP_OK) return;
    size_t n = sizeof *c;
    if (nvs_get_blob(h, "nets", c, &n) != ESP_OK || n != sizeof *c || c->n > MAX_NETS) memset(c, 0, sizeof *c);
    nvs_close(h);
}

static int creds_save(const creds_t *c) {
    nvs_handle_t h;
    if (nvs_open("wifi_cred", NVS_READWRITE, &h) != ESP_OK) return CA_ERR_IO;
    esp_err_t e = nvs_set_blob(h, "nets", c, sizeof *c);
    if (e == ESP_OK) e = nvs_commit(h);
    nvs_close(h);
    return e == ESP_OK ? CA_OK : CA_ERR_IO;
}

/* ---------------------------------------------------------------- WebSocket */
static int ws_send(void *tctx, const uint8_t *rec, size_t len) {
    wsc_t *c = tctx;
    if (!c->used || !s_httpd) return CA_ERR_IO;
    httpd_ws_frame_t f = {.final = true, .type = HTTPD_WS_TYPE_BINARY, .payload = (uint8_t *)rec, .len = len};
    return httpd_ws_send_frame_async(s_httpd, c->fd, &f) == ESP_OK ? CA_OK : CA_ERR_AGAIN;
}

static wsc_t *ws_find(int fd) {
    for (int i = 0; i < WS_MAX; i++)
        if (s_ws[i].used && s_ws[i].fd == fd) return &s_ws[i];
    return NULL;
}

/* A socket's link. ESP-IDF does not always call the handler for the opening
 * handshake (the first call can already be a data frame), so the link is
 * attached on the first call for a socket, whichever it is. */
static wsc_t *ws_attach(int fd) {
    xSemaphoreTake(s_mu, portMAX_DELAY);
    wsc_t *c = ws_find(fd);
    for (int i = 0; i < WS_MAX && !c; i++)
        if (!s_ws[i].used) {
            c = &s_ws[i];
            c->used = true;
            c->fd = fd;
            c->link = svc_link_open(s_svc, CA_T_WS, ws_send, c, 1u << 20);
            if (!c->link) {
                c->used = false;
                c = NULL;
                break;
            }
            CA_LOGI(TAG, "WebSocket client connected (fd %d)", fd);
        }
    xSemaphoreGive(s_mu);
    return c;
}

static esp_err_t ws_handler(httpd_req_t *req) {
    int fd = httpd_req_to_sockfd(req);
    wsc_t *c = ws_attach(fd);
    if (!c) return ESP_FAIL;
    if (req->method == HTTP_GET) return ESP_OK; /* handshake */
    httpd_ws_frame_t f = {0};
    if (httpd_ws_recv_frame(req, &f, 0) != ESP_OK) return ESP_FAIL;
    if (f.type != HTTPD_WS_TYPE_BINARY || !f.len || f.len > 65536) return ESP_OK;
    uint8_t *buf = ca_big_alloc(f.len);
    if (!buf) return ESP_ERR_NO_MEM;
    f.payload = buf;
    esp_err_t e = httpd_ws_recv_frame(req, &f, f.len);
    if (e == ESP_OK) svc_on_record(s_svc, c->link, buf, f.len);
    ca_big_free(buf);
    return e;
}

static void ws_close(httpd_handle_t hd, int fd) {
    xSemaphoreTake(s_mu, portMAX_DELAY);
    wsc_t *c = ws_find(fd);
    if (c) {
        svc_link_close(s_svc, c->link);
        c->used = false;
    }
    xSemaphoreGive(s_mu);
    close(fd);
}

static void httpd_up(void) {
    if (s_httpd) return;
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = s_port;
    cfg.ctrl_port = s_port + 1;
    cfg.max_open_sockets = WS_MAX;
    cfg.lru_purge_enable = true;
    cfg.close_fn = ws_close;
    cfg.stack_size = 8192;
    cfg.core_id = 0;
    if (httpd_start(&s_httpd, &cfg) != ESP_OK) {
        CA_LOGE(TAG, "httpd start failed");
        return;
    }
    httpd_uri_t u = {.uri = "/v1", .method = HTTP_GET, .handler = ws_handler, .is_websocket = true};
    httpd_register_uri_handler(s_httpd, &u);
    CA_LOGI(TAG, "WebSocket server on ws://%s:%u/v1", s_ip, s_port);
}

static void mdns_up(void) {
    static bool done;
    if (done) return;
    if (mdns_init() != ESP_OK) return;
    mdns_hostname_set(s_host);
    mdns_instance_name_set(s_host);
    mdns_txt_item_t txt[1] = {{"id", s_host}};
    mdns_service_add(s_host, "_canadjust", "_tcp", s_port, txt, 1);
    done = true;
    CA_LOGI(TAG, "mDNS: %s._canadjust._tcp / %s.local", s_host, s_host);
}

/* ---------------------------------------------------------------- events */
static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data) {
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        if (s_connected) CA_LOGW(TAG, "disconnected from '%s' - Bluetooth remains available", s_ssid);
        s_connected = false;
        s_connecting = false;
        s_ip[0] = 0;
        s_next_try = esp_timer_get_time() + (uint64_t)s_backoff_s * 1000000u;
        s_backoff_s = s_backoff_s >= 600 ? 600 : s_backoff_s * 2;
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = data;
        snprintf(s_ip, sizeof s_ip, IPSTR, IP2STR(&e->ip_info.ip));
        s_connected = true;
        s_connecting = false;
        s_backoff_s = 30;
        CA_LOGI(TAG, "connected to '%s', ip %s", s_ssid, s_ip);
        httpd_up();
        mdns_up();
    }
}

static int ensure_started(void) {
    if (s_started) return CA_OK;
    if (esp_wifi_start() != ESP_OK) return CA_ERR_IO;
    s_started = true;
    return CA_OK;
}

/* ---------------------------------------------------------------- platform API */
static int wifi_scan(void *ctx, ca_wifi_net_t *out, int max) {
    if (s_profile == CA_PROFILE_BT_ONLY) return CA_ERR_STATE;
    if (ensure_started()) return CA_ERR_IO;
    s_scanning = true;
    wifi_scan_config_t sc = {.show_hidden = false};
    esp_err_t e = esp_wifi_scan_start(&sc, true);
    s_scanning = false;
    if (e != ESP_OK) return CA_ERR_BUSY;
    uint16_t n = (uint16_t)max;
    wifi_ap_record_t *r = calloc(n, sizeof *r);
    if (!r) return CA_ERR_NO_SPACE;
    esp_wifi_scan_get_ap_records(&n, r);
    int k = 0;
    for (int i = 0; i < n; i++) {
        if (!r[i].ssid[0]) continue;
        bool dup = false;
        for (int j = 0; j < k; j++) dup |= !strcmp(out[j].ssid, (char *)r[i].ssid);
        if (dup) continue;
        snprintf(out[k].ssid, sizeof out[k].ssid, "%s", (char *)r[i].ssid);
        out[k].rssi = r[i].rssi;
        out[k].secure = r[i].authmode != WIFI_AUTH_OPEN;
        out[k].priority = 0;
        k++;
    }
    free(r);
    return k;
}

static int wifi_add(void *ctx, const char *ssid, const char *psk, uint8_t prio) {
    creds_t c;
    creds_load(&c);
    int slot = -1;
    for (uint32_t i = 0; i < c.n; i++)
        if (!strcmp(c.nets[i].ssid, ssid)) slot = (int)i;
    if (slot < 0) {
        if (c.n >= MAX_NETS) return CA_ERR_NO_SPACE;
        slot = (int)c.n++;
    }
    snprintf(c.nets[slot].ssid, sizeof c.nets[slot].ssid, "%s", ssid);
    snprintf(c.nets[slot].psk, sizeof c.nets[slot].psk, "%s", psk);
    c.nets[slot].prio = prio;
    int r = creds_save(&c);
    memset(&c, 0, sizeof c);
    s_next_try = 0; /* try now */
    s_backoff_s = 30;
    CA_LOGI(TAG, "network '%s' saved", ssid);
    return r;
}

static int wifi_forget(void *ctx, const char *ssid) {
    creds_t c;
    creds_load(&c);
    for (uint32_t i = 0; i < c.n; i++) {
        if (strcmp(c.nets[i].ssid, ssid)) continue;
        memmove(&c.nets[i], &c.nets[i + 1], sizeof(cred_t) * (c.n - i - 1));
        c.n--;
        int r = creds_save(&c);
        if (s_connected && !strcmp(s_ssid, ssid)) esp_wifi_disconnect();
        return r;
    }
    return CA_ERR_NOT_FOUND;
}

static int wifi_list(void *ctx, ca_wifi_net_t *out, int max) {
    creds_t c;
    creds_load(&c);
    int n = CA_MIN(max, (int)c.n);
    for (int i = 0; i < n; i++) {
        snprintf(out[i].ssid, sizeof out[i].ssid, "%s", c.nets[i].ssid);
        out[i].priority = c.nets[i].prio;
        out[i].secure = c.nets[i].psk[0] != 0;
        out[i].rssi = 0;
    }
    memset(&c, 0, sizeof c);
    return n;
}

static void wifi_status(void *ctx, ca_wifi_status_t *st) {
    st->connected = s_connected;
    snprintf(st->ip, sizeof st->ip, "%s", s_ip);
    snprintf(st->ssid, sizeof st->ssid, "%s", s_connected ? s_ssid : "");
}

void ca_esp_wifi_profile(ca_profile_t p) {
    s_profile = p;
    if (p == CA_PROFILE_BT_ONLY && s_started) {
        esp_wifi_stop();
        s_started = s_connected = s_connecting = false;
        s_ip[0] = 0;
        CA_LOGI(TAG, "Bluetooth-only profile: Wi-Fi off");
    } else {
        s_next_try = 0;
    }
}

/* Choose the best configured network that is visible right now. */
static void try_connect(void) {
    creds_t c;
    creds_load(&c);
    if (!c.n) return;
    if (ensure_started()) return;
    wifi_scan_config_t sc = {0};
    if (esp_wifi_scan_start(&sc, true) != ESP_OK) return;
    uint16_t n = 24;
    wifi_ap_record_t *r = calloc(n, sizeof *r);
    if (!r) return;
    esp_wifi_scan_get_ap_records(&n, r);
    int best = -1, best_rssi = -127;
    for (uint32_t i = 0; i < c.n; i++) {
        for (int k = 0; k < n; k++) {
            if (strcmp((char *)r[k].ssid, c.nets[i].ssid)) continue;
            if (best < 0 || c.nets[i].prio > c.nets[best].prio || (c.nets[i].prio == c.nets[best].prio && r[k].rssi > best_rssi)) {
                best = (int)i;
                best_rssi = r[k].rssi;
            }
        }
    }
    free(r);
    if (best < 0) {
        CA_LOGI(TAG, "no configured network in range - staying on Bluetooth");
        s_next_try = esp_timer_get_time() + (uint64_t)s_backoff_s * 1000000u;
        s_backoff_s = s_backoff_s >= 600 ? 600 : s_backoff_s * 2;
        memset(&c, 0, sizeof c);
        return;
    }
    wifi_config_t wc = {0};
    snprintf((char *)wc.sta.ssid, sizeof wc.sta.ssid, "%s", c.nets[best].ssid);
    snprintf((char *)wc.sta.password, sizeof wc.sta.password, "%s", c.nets[best].psk);
    wc.sta.threshold.authmode = c.nets[best].psk[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    wc.sta.pmf_cfg.capable = true;
    snprintf(s_ssid, sizeof s_ssid, "%s", c.nets[best].ssid);
    memset(&c, 0, sizeof c);
    esp_wifi_set_config(WIFI_IF_STA, &wc);
    memset(&wc, 0, sizeof wc);
    s_connecting = true;
    s_next_try = esp_timer_get_time() + 20000000u; /* connect timeout */
    CA_LOGI(TAG, "joining '%s'", s_ssid);
    esp_wifi_connect();
}

static void conn_task(void *arg) {
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        if (s_profile == CA_PROFILE_BT_ONLY || s_connected || s_scanning) continue;
        /* a blocking scan takes the shared radio from BLE for seconds: never during an upload */
        if (ca_esp_ota_busy()) continue;
        uint64_t now = esp_timer_get_time();
        if (now < s_next_try) continue;
        if (s_connecting) { /* timed out */
            esp_wifi_disconnect();
            s_connecting = false;
        }
        try_connect();
    }
}

void ca_esp_wifi_attach(svc_t *svc) { s_svc = svc; }

int ca_esp_wifi_init(svc_t *svc, ca_platform_t *p, const char *hostname, uint16_t port) {
    s_svc = svc;
    s_port = port;
    s_mu = xSemaphoreCreateMutex();
    snprintf(s_host, sizeof s_host, "%s", hostname);
    for (char *c = s_host; *c; c++)
        if (*c >= 'A' && *c <= 'Z') *c = (char)(*c - 'A' + 'a');
    p->wifi_scan = wifi_scan;
    p->wifi_add = wifi_add;
    p->wifi_forget = wifi_forget;
    p->wifi_list = wifi_list;
    p->wifi_status = wifi_status;
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_t *sta = esp_netif_create_default_wifi_sta();
    esp_netif_set_hostname(sta, s_host);
    wifi_init_config_t wc = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&wc));
    esp_wifi_set_storage(WIFI_STORAGE_RAM); /* credentials are managed in encrypted NVS by us */
    esp_wifi_set_mode(WIFI_MODE_STA);
    esp_wifi_set_ps(WIFI_PS_MIN_MODEM); /* required for BLE coexistence */
    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_event, NULL);
    xTaskCreatePinnedToCore(conn_task, "conn_mgr", 4096, NULL, 6, NULL, 0);
    return CA_OK;
}

/* Plain-text INFO characteristic: lets an app discover the Wi-Fi address before authenticating. */
#include "esp_app_desc.h"
void ca_esp_ble_info(char *buf, size_t cap) {
    snprintf(buf, cap, "id=%s;fw=%s;proto=%d;profile=%d;ip=%s;port=%u", s_host, esp_app_get_description()->version,
             SVC_PROTOCOL_VERSION, (int)s_profile, s_connected ? s_ip : "", s_port);
}
