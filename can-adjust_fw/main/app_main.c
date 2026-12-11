/*
 * can-adjust firmware entry point.
 *
 * Tasks:
 *   engine  (core 1, prio 20) CAN I/O, bridge, diagnostics, routines - woken by INT1 or every 1 ms
 *   sim     (core 0, prio 18) simulated world (sim variants only), 1 ms steps
 *   service (core 0, prio 10) protocol events/streaming every 5 ms
 *   NimBLE host, httpd, conn_mgr, serial, button (core 0)
 */
#include <stdio.h>

#include "ca/engine.h"
#include "ca/service.h"
#include "ca/sim.h"
#include "ca/sim_ecu.h"
#include "ca_esp/ca_esp.h"
#include "driver/gpio.h"
#include "esp_app_desc.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

#define TAG "main"

#if CONFIG_CA_VARIANT_PCB
#define VARIANT "pcb"
#elif CONFIG_CA_VARIANT_PCB_SIM
#define VARIANT "pcb-sim"
#elif CONFIG_CA_VARIANT_SIM_ECU
#define VARIANT "sim-ecu"
#else
#define VARIANT "devkit-sim"
#endif

TaskHandle_t g_engine_task;
#if CONFIG_CA_VARIANT_SIM_ECU
static sim_ecu_t s_sim_ecu;
static ca_platform_t s_plat;

static void sim_ecu_task(void *arg) {
    (void)arg;
    uint64_t last_log = 0;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, 1);
        uint64_t now = (uint64_t)esp_timer_get_time();
        sim_ecu_poll(&s_sim_ecu, now);
        if (now - last_log >= 5000000ull) {
            last_log = now;
            CA_LOGI(TAG, "sim-ecu: rx=%u tx=%u drop=%u tec=%u rec=%u", (unsigned)s_sim_ecu.rx_from_bus,
                    (unsigned)s_sim_ecu.tx_to_bus, (unsigned)s_sim_ecu.txq_dropped, (unsigned)s_sim_ecu.mcp.stats.tec,
                    (unsigned)s_sim_ecu.mcp.stats.rec);
        }
    }
}
#else
static engine_t *s_eng;
static svc_t *s_svc;
static ca_platform_t s_plat;
#if CONFIG_CA_SIM
static sim_world_t s_world;

static int sim_spi0(void *ctx, const uint8_t *tx, uint8_t *rx, size_t n) { return sim_world_spi(ctx, 0, tx, rx, n); }
static int sim_spi1(void *ctx, const uint8_t *tx, uint8_t *rx, size_t n) { return sim_world_spi(ctx, 1, tx, rx, n); }
static void sim_pin(void *ctx, int pb, bool lvl) {
    if (lvl && s_eng && (pb & 1)) {
        engine_notify_irq(s_eng, pb >> 1);
        if (g_engine_task) xTaskNotifyGive(g_engine_task);
    }
}

static void sim_task(void *arg) {
    for (;;) {
        sim_world_advance(&s_world, (uint64_t)esp_timer_get_time());
        vTaskDelay(1); /* always yield: IDLE0 must run (task watchdog) */
    }
}
#endif

static void engine_task(void *arg) {
    for (;;) {
        ulTaskNotifyTake(pdTRUE, 1);
        engine_poll(s_eng, (uint64_t)esp_timer_get_time());
    }
}

static void service_task(void *arg) {
    bool term = ca_hal_get_can2_term();
    for (;;) {
        svc_poll(s_svc, (uint64_t)esp_timer_get_time());
        eng_bus_cfg_t c;
        if (engine_get_bus_cfg(s_eng, CA_BUS_TOOL, &c) == CA_OK && c.termination != term) {
            term = c.termination;
            ca_hal_set_can2_term(term);
        }
        vTaskDelay(pdMS_TO_TICKS(5));
    }
}

/* BOOT button held for 3 s opens the pairing window for 120 s. */
static void button_task(void *arg) {
    gpio_config_t c = {.pin_bit_mask = 1ull << CONFIG_CA_PIN_BUTTON, .mode = GPIO_MODE_INPUT, .pull_up_en = GPIO_PULLUP_ENABLE};
    gpio_config(&c);
    int held = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(50));
        if (gpio_get_level(CONFIG_CA_PIN_BUTTON) == 0) {
            if (++held == 60) svc_open_pairing(s_svc, 120);
        } else {
            held = 0;
        }
    }
}
#endif /* !CONFIG_CA_VARIANT_SIM_ECU */

void app_main(void) {
    esp_err_t e = nvs_flash_init();
    if (e == ESP_ERR_NVS_NO_FREE_PAGES || e == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        e = nvs_flash_init();
    }
    ESP_ERROR_CHECK(e);
    ca_esp_storage_mount();
    const esp_app_desc_t *app = esp_app_get_description();
    ca_esp_platform_init(&s_plat, app->version, VARIANT);
    CA_LOGI(TAG, "can-adjust %s (%s) device %s", app->version, VARIANT, s_plat.device_id);

#if CONFIG_CA_VARIANT_SIM_ECU
    mcp_spi_t spi[CA_BUS_COUNT];
    ESP_ERROR_CHECK(ca_esp_spi_init(spi) == CA_OK ? ESP_OK : ESP_FAIL);
    ca_esp_int_init(NULL);
    ca_esp_set_termination(CONFIG_CA_SIM_ECU_BUS == CA_BUS_TOOL);
    int sr = sim_ecu_init(&s_sim_ecu, &spi[CONFIG_CA_SIM_ECU_BUS], (uint8_t)CONFIG_CA_SIM_ECU_BUS,
                          CONFIG_CA_SIM_ECU_SCENARIO, 40000000u, (uint64_t)esp_timer_get_time());
    if (sr != CA_OK) {
        CA_LOGE(TAG, "sim-ecu start failed (%d)", sr);
        return;
    }
    xTaskCreatePinnedToCore(sim_ecu_task, "sim_ecu", 8192, NULL, 20, &g_engine_task, 1);
    vTaskDelay(pdMS_TO_TICKS(2000));
    if (s_sim_ecu.ready && s_sim_ecu.mcp.ready) ca_esp_ota_mark_valid();
    else CA_LOGE(TAG, "sim-ecu self-test failed: image stays pending");
    return;
#else
    engine_cfg_t ec = {0};
    for (int b = 0; b < CA_BUS_COUNT; b++) {
        ec.bus[b].nominal_bps = 500000;
        ec.bus[b].auto_baud = true;
        ec.bus[b].termination = b == CA_BUS_TOOL;
    }
    ec.auto_pass = true;
    sim_world_t *world = NULL;
#if CONFIG_CA_SIM
    ESP_ERROR_CHECK(sim_world_init(&s_world, CONFIG_CA_SIM_SCENARIO, (uint64_t)esp_timer_get_time()) == CA_OK ? ESP_OK : ESP_FAIL);
    sim_world_set_pin_cb(&s_world, sim_pin, NULL);
    ec.spi[0] = (mcp_spi_t){sim_spi0, &s_world};
    ec.spi[1] = (mcp_spi_t){sim_spi1, &s_world};
    world = &s_world;
#else
    ESP_ERROR_CHECK(ca_esp_spi_init(ec.spi) == CA_OK ? ESP_OK : ESP_FAIL);
    ca_esp_int_init(&s_eng);
#endif
    if (engine_create(&s_eng, &ec) != CA_OK) {
        CA_LOGE(TAG, "engine start failed");
        return;
    }
    /* platform hooks must be complete before svc_create(), which copies them */
    ca_esp_wifi_init(NULL, &s_plat, s_plat.device_id, CONFIG_CA_WS_PORT);
    s_svc = svc_create(s_eng, &s_plat, world);
    if (!s_svc) {
        CA_LOGE(TAG, "service start failed");
        return;
    }
    ca_esp_wifi_attach(s_svc);
    ca_esp_serial_start(s_svc, s_eng, world);
    ca_esp_ble_start(s_svc, s_plat.device_id);
    ca_esp_wifi_profile(svc_profile(s_svc));

    xTaskCreatePinnedToCore(engine_task, "engine", 8192, NULL, 20, &g_engine_task, 1);
#if CONFIG_CA_SIM
    xTaskCreatePinnedToCore(sim_task, "sim", 8192, NULL, 18, NULL, 0);
#endif
    xTaskCreatePinnedToCore(service_task, "service", 8192, NULL, 10, NULL, 0);
    xTaskCreatePinnedToCore(button_task, "button", 2048, NULL, 5, NULL, 0);

    /* self-test before accepting a freshly updated image */
    vTaskDelay(pdMS_TO_TICKS(2000));
    eng_status_t st;
    engine_status(s_eng, &st);
    if (st.bus[0].up && st.bus[1].up) ca_esp_ota_mark_valid();
    else CA_LOGE(TAG, "self-test failed (CAN controllers not up): image stays pending, rollback on next reset");
#endif /* !CONFIG_CA_VARIANT_SIM_ECU */
}
