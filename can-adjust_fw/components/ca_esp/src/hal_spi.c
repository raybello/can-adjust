/*
 * SPI + interrupt HAL for the two MCP2518FD controllers on the can-adjust PCB.
 * Shared SPI2 (FSPI IO-MUX pins), one device per controller, polling
 * transactions (lowest latency for the short transfers the driver issues).
 * INT1 (RX) lines wake the engine task; the engine also polls as a fallback.
 */
#include "ca/common.h"
#include "ca_esp/ca_esp.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#define TAG "hal"
#define XFER_MAX 96

typedef struct {
    spi_device_handle_t dev;
    uint8_t *tx, *rx;
} spi_ctx_t;

static spi_ctx_t s_ctx[CA_BUS_COUNT];
static engine_t **s_eng;
static bool s_can2_term = true; /* H1/Q1: default-on 120 ohm CAN2 termination on boot */
static bool s_can2_term_init;
extern TaskHandle_t g_engine_task;

static int xfer(void *ctx, const uint8_t *tx, uint8_t *rx, size_t n) {
    spi_ctx_t *c = ctx;
    if (n > XFER_MAX) return -1;
    memcpy(c->tx, tx, n);
    spi_transaction_t t = {.length = n * 8, .tx_buffer = c->tx, .rx_buffer = c->rx};
    if (spi_device_polling_transmit(c->dev, &t) != ESP_OK) return -1;
    memcpy(rx, c->rx, n);
    return 0;
}

int ca_esp_spi_init(mcp_spi_t out[CA_BUS_COUNT]) {
    spi_bus_config_t bus = {
        .mosi_io_num = CONFIG_CA_PIN_MOSI,
        .miso_io_num = CONFIG_CA_PIN_MISO,
        .sclk_io_num = CONFIG_CA_PIN_SCK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = XFER_MAX,
    };
    esp_err_t e = spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO);
    if (e != ESP_OK) return CA_ERR_IO;
    const int cs[CA_BUS_COUNT] = {CONFIG_CA_PIN_CAN1_CS, CONFIG_CA_PIN_CAN2_CS};
    for (int b = 0; b < CA_BUS_COUNT; b++) {
        spi_device_interface_config_t d = {
            .clock_speed_hz = CONFIG_CA_SPI_HZ,
            .mode = 0,
            .spics_io_num = cs[b],
            .queue_size = 2,
            .cs_ena_pretrans = 1,
            .cs_ena_posttrans = 1,
        };
        if (spi_bus_add_device(SPI2_HOST, &d, &s_ctx[b].dev) != ESP_OK) return CA_ERR_IO;
        s_ctx[b].tx = heap_caps_malloc(XFER_MAX, MALLOC_CAP_DMA);
        s_ctx[b].rx = heap_caps_malloc(XFER_MAX, MALLOC_CAP_DMA);
        out[b].xfer = xfer;
        out[b].ctx = &s_ctx[b];
    }
    CA_LOGI(TAG, "SPI2 up: SCK=%d MOSI=%d MISO=%d CS1=%d CS2=%d @ %d Hz", CONFIG_CA_PIN_SCK, CONFIG_CA_PIN_MOSI,
            CONFIG_CA_PIN_MISO, CONFIG_CA_PIN_CAN1_CS, CONFIG_CA_PIN_CAN2_CS, CONFIG_CA_SPI_HZ);
    return CA_OK;
}

static void IRAM_ATTR isr(void *arg) {
    int bus = (int)(intptr_t)arg;
    if (s_eng && *s_eng) engine_notify_irq(*s_eng, bus);
    BaseType_t woke = pdFALSE;
    if (g_engine_task) vTaskNotifyGiveFromISR(g_engine_task, &woke);
    portYIELD_FROM_ISR(woke);
}

int ca_esp_int_init(engine_t **eng) {
    s_eng = eng;
    const int rx[CA_BUS_COUNT] = {CONFIG_CA_PIN_CAN1_INT_RX, CONFIG_CA_PIN_CAN2_INT_RX};
    gpio_install_isr_service(ESP_INTR_FLAG_IRAM);
    for (int b = 0; b < CA_BUS_COUNT; b++) {
        gpio_config_t c = {
            .pin_bit_mask = 1ull << rx[b],
            .mode = GPIO_MODE_INPUT,
            .pull_up_en = GPIO_PULLUP_ENABLE,
            .intr_type = GPIO_INTR_NEGEDGE,
        };
        gpio_config(&c);
        gpio_isr_handler_add(rx[b], isr, (void *)(intptr_t)b);
    }
    /* INT0 (TX) lines are configured as inputs only; TX completion is read from the TEF. */
    const int tx[CA_BUS_COUNT] = {CONFIG_CA_PIN_CAN1_INT_TX, CONFIG_CA_PIN_CAN2_INT_TX};
    for (int b = 0; b < CA_BUS_COUNT; b++) {
        gpio_config_t c = {.pin_bit_mask = 1ull << tx[b], .mode = GPIO_MODE_INPUT, .pull_up_en = GPIO_PULLUP_ENABLE};
        gpio_config(&c);
    }
    ca_hal_set_can2_term(s_can2_term);
    return CA_OK;
}

void ca_hal_set_can2_term(bool enable) {
    s_can2_term = enable;
#if CONFIG_CA_PIN_CAN2_TERM >= 0 && !CONFIG_CA_VARIANT_DEVKIT_SIM
    if (!s_can2_term_init) {
        gpio_config_t t = {.pin_bit_mask = 1ull << CONFIG_CA_PIN_CAN2_TERM, .mode = GPIO_MODE_OUTPUT};
        gpio_config(&t);
        s_can2_term_init = true;
    }
    gpio_set_level(CONFIG_CA_PIN_CAN2_TERM, enable ? 1 : 0);
#endif
    CA_LOGI(TAG, "CAN2 120-ohm termination %s", enable ? "ON" : "OFF");
}

bool ca_hal_get_can2_term(void) { return s_can2_term; }

void ca_esp_set_termination(bool on) { ca_hal_set_can2_term(on); }
