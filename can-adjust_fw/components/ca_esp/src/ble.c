/*
 * BLE transport (NimBLE). Custom 128-bit service:
 *   5CA1AB1E-CA0D-4D57-9A4E-000000000000  service
 *   ...0001 RX   write / write-without-response  (app -> device byte stream)
 *   ...0002 TX   notify                           (device -> app byte stream)
 *   ...0003 INFO read                             ("id=..;fw=..;ip=..;profile=..")
 * Records travel as u16-LE length + bytes over the ordered GATT stream and are
 * split into MTU-sized chunks. Link-layer security: LE Secure Connections,
 * "Just Works" bonding when the central asks for it; authentication and
 * encryption of the protocol itself happen at the application layer.
 */
#include <stdio.h>
#include <string.h>

#include "ca/common.h"
#include "ca_esp/ca_esp.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

#define TAG "ble"
#define MAX_CONN 2
#define RX_CAP (32 * 1024) /* room for pipelined OTA chunks (window x ~1.8 KB) */
#define TX_CAP (32 * 1024)

void ble_store_config_init(void);

/* 5CA1AB1E-CA0D-4D57-9A4E-0000000000xx, little-endian */
#define CA_UUID(x) BLE_UUID128_INIT(x, 0x00, 0x00, 0x00, 0x00, 0x00, 0x4E, 0x9A, 0x57, 0x4D, 0x0D, 0xCA, 0x1E, 0xAB, 0xA1, 0x5C)
static const ble_uuid128_t k_svc = CA_UUID(0x00);
static const ble_uuid128_t k_rx = CA_UUID(0x01);
static const ble_uuid128_t k_tx = CA_UUID(0x02);
static const ble_uuid128_t k_info = CA_UUID(0x03);

typedef struct {
    bool used;
    uint16_t conn;
    uint16_t mtu;
    bool subscribed;
    svc_link_t *link;
    uint8_t *rx;
    size_t rx_len;
    /* TX byte stream (u16 len | record)*: records enter whole or not at all, so the
     * framing survives congestion; drained as the stack accepts notifications */
    uint8_t *tx;
    size_t tx_head, tx_used;
    uint32_t tx_dropped;
} bconn_t;

static svc_t *s_svc;
static bconn_t s_conn[MAX_CONN];
static uint16_t s_tx_handle;
static uint8_t s_own_addr;
static char s_name[24];

static int gap_event(struct ble_gap_event *ev, void *arg);

static bconn_t *find(uint16_t h) {
    for (int i = 0; i < MAX_CONN; i++)
        if (s_conn[i].used && s_conn[i].conn == h) return &s_conn[i];
    return NULL;
}

static SemaphoreHandle_t s_txmu;

/* Push as many queued bytes as the stack accepts right now.
 * NOTE: ble_gatts_notify_custom() raises BLE_GAP_EVENT_NOTIFY_TX synchronously in
 * the caller's context, so the event handler must only *try* to drain (wait=false):
 * a blocking take there would deadlock on our own mutex. */
static void drain_ex(bconn_t *c, bool wait) {
    if (xSemaphoreTake(s_txmu, wait ? portMAX_DELAY : 0) != pdTRUE) return;
    size_t chunk = (c->mtu > 23 ? c->mtu : 23) - 3;
    while (c->used && c->subscribed && c->tx_used) {
        size_t n = CA_MIN(chunk, c->tx_used);
        struct os_mbuf *om = ble_hs_mbuf_from_flat(NULL, 0);
        if (!om) break;
        size_t first = CA_MIN(n, TX_CAP - c->tx_head);
        if (os_mbuf_append(om, c->tx + c->tx_head, first) || (n > first && os_mbuf_append(om, c->tx, n - first))) {
            os_mbuf_free_chain(om);
            break;
        }
        if (ble_gatts_notify_custom(c->conn, s_tx_handle, om)) break; /* stack full: resume on NOTIFY_TX */
        c->tx_head = (c->tx_head + n) % TX_CAP;
        c->tx_used -= n;
    }
    xSemaphoreGive(s_txmu);
}

static void drain(bconn_t *c) { drain_ex(c, true); }

static int link_send(void *tctx, const uint8_t *rec, size_t len) {
    bconn_t *c = tctx;
    if (!c->used || !c->subscribed || len > 0xFFFF) return CA_ERR_AGAIN;
    xSemaphoreTake(s_txmu, portMAX_DELAY);
    if (c->tx_used + len + 2 > TX_CAP) {
        c->tx_dropped++;
        xSemaphoreGive(s_txmu);
        return CA_ERR_AGAIN; /* whole record dropped; framing intact */
    }
    uint8_t hdr[2] = {(uint8_t)len, (uint8_t)(len >> 8)};
    size_t tail = (c->tx_head + c->tx_used) % TX_CAP;
    for (size_t i = 0; i < len + 2; i++) {
        c->tx[tail] = i < 2 ? hdr[i] : rec[i - 2];
        tail = (tail + 1) % TX_CAP;
    }
    c->tx_used += len + 2;
    xSemaphoreGive(s_txmu);
    drain(c);
    return CA_OK;
}

static void drain_timer(void *arg) {
    for (int i = 0; i < MAX_CONN; i++)
        if (s_conn[i].used && s_conn[i].tx_used) drain(&s_conn[i]);
}

static void rx_bytes(bconn_t *c, const uint8_t *d, size_t n) {
    if (c->rx_len + n > RX_CAP) {
        CA_LOGW(TAG, "rx overflow, dropping stream");
        c->rx_len = 0;
        return;
    }
    memcpy(c->rx + c->rx_len, d, n);
    c->rx_len += n;
    for (;;) {
        if (c->rx_len < 2) return;
        size_t len = (size_t)c->rx[0] | ((size_t)c->rx[1] << 8);
        if (len + 2 > RX_CAP) {
            c->rx_len = 0;
            return;
        }
        if (c->rx_len < len + 2) return;
        if (c->link) svc_on_record(s_svc, c->link, c->rx + 2, len);
        memmove(c->rx, c->rx + 2 + len, c->rx_len - 2 - len);
        c->rx_len -= 2 + len;
    }
}

static int chr_access(uint16_t conn, uint16_t attr, struct ble_gatt_access_ctxt *ctxt, void *arg) {
    if (ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR) {
        bconn_t *c = find(conn);
        if (!c) return BLE_ATT_ERR_UNLIKELY;
        uint8_t buf[520];
        uint16_t n = 0;
        if (ble_hs_mbuf_to_flat(ctxt->om, buf, sizeof buf, &n)) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
        rx_bytes(c, buf, n);
        return 0;
    }
    if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR) {
        char info[128];
        ca_esp_ble_info(info, sizeof info);
        return os_mbuf_append(ctxt->om, info, strlen(info)) ? BLE_ATT_ERR_INSUFFICIENT_RES : 0;
    }
    return BLE_ATT_ERR_UNLIKELY;
}

static const struct ble_gatt_svc_def k_svcs[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &k_svc.u,
        .characteristics =
            (struct ble_gatt_chr_def[]){
                {.uuid = &k_rx.u, .access_cb = chr_access, .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP},
                {.uuid = &k_tx.u, .access_cb = chr_access, .flags = BLE_GATT_CHR_F_NOTIFY, .val_handle = &s_tx_handle},
                {.uuid = &k_info.u, .access_cb = chr_access, .flags = BLE_GATT_CHR_F_READ},
                {0},
            },
    },
    {0},
};

static void advertise(void) {
    int active = 0;
    for (int i = 0; i < MAX_CONN; i++) active += s_conn[i].used;
    if (active >= MAX_CONN) return;
    struct ble_hs_adv_fields f = {0};
    f.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    f.uuids128 = (ble_uuid128_t *)&k_svc;
    f.num_uuids128 = 1;
    f.uuids128_is_complete = 1;
    f.tx_pwr_lvl_is_present = 1;
    f.tx_pwr_lvl = BLE_HS_ADV_TX_PWR_LVL_AUTO;
    int rc = ble_gap_adv_set_fields(&f);
    struct ble_hs_adv_fields r = {0};
    r.name = (uint8_t *)s_name;
    r.name_len = (uint8_t)strlen(s_name);
    r.name_is_complete = 1;
    if (!rc) rc = ble_gap_adv_rsp_set_fields(&r);
    struct ble_gap_adv_params p = {0};
    p.conn_mode = BLE_GAP_CONN_MODE_UND;
    p.disc_mode = BLE_GAP_DISC_MODE_GEN;
    p.itvl_min = BLE_GAP_ADV_ITVL_MS(100);
    p.itvl_max = BLE_GAP_ADV_ITVL_MS(200);
    if (!rc) rc = ble_gap_adv_start(s_own_addr, NULL, BLE_HS_FOREVER, &p, gap_event, NULL);
    if (rc && rc != BLE_HS_EALREADY) CA_LOGW(TAG, "advertising failed: %d", rc);
}

static int gap_event(struct ble_gap_event *ev, void *arg) {
    switch (ev->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (ev->connect.status == 0) {
            bconn_t *c = NULL;
            for (int i = 0; i < MAX_CONN && !c; i++)
                if (!s_conn[i].used) c = &s_conn[i];
            if (!c) {
                ble_gap_terminate(ev->connect.conn_handle, BLE_ERR_CONN_LIMIT);
                break;
            }
            uint8_t *keep = c->rx, *keep_tx = c->tx;
            xSemaphoreTake(s_txmu, portMAX_DELAY);
            memset(c, 0, sizeof *c);
            c->rx = keep ? keep : ca_big_alloc(RX_CAP);
            c->tx = keep_tx ? keep_tx : ca_big_alloc(TX_CAP);
            xSemaphoreGive(s_txmu);
            c->used = true;
            c->conn = ev->connect.conn_handle;
            c->mtu = 23;
            c->link = svc_link_open(s_svc, CA_T_BLE, link_send, c, 65535);
            ble_gattc_exchange_mtu(c->conn, NULL, NULL);
            /* 2M PHY + data length extension for throughput */
            ble_gap_set_prefered_le_phy(c->conn, BLE_GAP_LE_PHY_2M_MASK, BLE_GAP_LE_PHY_2M_MASK, BLE_GAP_LE_PHY_CODED_ANY);
            ble_gap_set_data_len(c->conn, 251, 2120);
            /* ask for a 15-30 ms connection interval (the central decides) */
            struct ble_gap_upd_params up = {.itvl_min = 12, .itvl_max = 24, .latency = 0, .supervision_timeout = 400,
                                            .min_ce_len = 0, .max_ce_len = 0};
            ble_gap_update_params(c->conn, &up);
            CA_LOGI(TAG, "connected (handle %u)", c->conn);
        }
        advertise();
        break;
    case BLE_GAP_EVENT_DISCONNECT: {
        bconn_t *c = find(ev->disconnect.conn.conn_handle);
        if (c) {
            svc_link_close(s_svc, c->link);
            xSemaphoreTake(s_txmu, portMAX_DELAY);
            c->used = false;
            c->link = NULL;
            c->tx_used = 0;
            xSemaphoreGive(s_txmu);
        }
        CA_LOGI(TAG, "disconnected (reason 0x%x)", ev->disconnect.reason);
        advertise();
        break;
    }
    case BLE_GAP_EVENT_ADV_COMPLETE: advertise(); break;
    case BLE_GAP_EVENT_NOTIFY_TX: {
        bconn_t *c = find(ev->notify_tx.conn_handle);
        if (c && c->tx_used) drain_ex(c, false); /* may be inside drain(): never block here */
        break;
    }
    case BLE_GAP_EVENT_CONN_UPDATE: {
        struct ble_gap_conn_desc d;
        if (ble_gap_conn_find(ev->conn_update.conn_handle, &d) == 0)
            CA_LOGI(TAG, "connection interval %u.%02u ms", d.conn_itvl * 125 / 100, (d.conn_itvl * 125) % 100);
        break;
    }
    case BLE_GAP_EVENT_SUBSCRIBE: {
        bconn_t *c = find(ev->subscribe.conn_handle);
        if (c && ev->subscribe.attr_handle == s_tx_handle) c->subscribed = ev->subscribe.cur_notify;
        break;
    }
    case BLE_GAP_EVENT_MTU: {
        bconn_t *c = find(ev->mtu.conn_handle);
        if (c) c->mtu = ev->mtu.value;
        CA_LOGI(TAG, "MTU %u", ev->mtu.value);
        break;
    }
    case BLE_GAP_EVENT_REPEAT_PAIRING: {
        /* the phone forgot its bond: drop ours and let it pair again */
        struct ble_gap_conn_desc d;
        if (ble_gap_conn_find(ev->repeat_pairing.conn_handle, &d) == 0) ble_store_util_delete_peer(&d.peer_id_addr);
        return BLE_GAP_REPEAT_PAIRING_RETRY;
    }
    default: break;
    }
    return 0;
}

static void on_sync(void) {
    ble_hs_util_ensure_addr(0);
    ble_hs_id_infer_auto(0, &s_own_addr);
    advertise();
    CA_LOGI(TAG, "advertising as '%s'", s_name);
}

static void on_reset(int reason) { CA_LOGW(TAG, "host reset (%d)", reason); }

static void host_task(void *p) {
    nimble_port_run();
    nimble_port_freertos_deinit();
}

int ca_esp_ble_start(svc_t *svc, const char *name) {
    s_svc = svc;
    snprintf(s_name, sizeof s_name, "%s", name);
    s_txmu = xSemaphoreCreateMutex();
    static esp_timer_handle_t t;
    esp_timer_create_args_t ta = {.callback = drain_timer, .name = "ble_drain"};
    esp_timer_create(&ta, &t);
    esp_timer_start_periodic(t, 10000);
    if (nimble_port_init() != ESP_OK) return CA_ERR_IO;
    ble_hs_cfg.sync_cb = on_sync;
    ble_hs_cfg.reset_cb = on_reset;
    ble_hs_cfg.store_status_cb = ble_store_util_status_rr;
    ble_hs_cfg.sm_io_cap = BLE_SM_IO_CAP_NO_IO;
    ble_hs_cfg.sm_bonding = 1;
    ble_hs_cfg.sm_mitm = 0;
    ble_hs_cfg.sm_sc = 1;
    ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_svc_gap_init();
    ble_svc_gatt_init();
    if (ble_gatts_count_cfg(k_svcs) || ble_gatts_add_svcs(k_svcs)) return CA_ERR_IO;
    ble_svc_gap_device_name_set(s_name);
    ble_att_set_preferred_mtu(247);
    ble_store_config_init();
    nimble_port_freertos_init(host_task);
    return CA_OK;
}
