/*
 * USB-Serial-JTAG: protocol transport + text console on one port.
 *   Protocol frames: 0x00 | COBS(record | crc16-ccitt BE) | 0x00
 *   Everything else is console text (lines). Device logs are written through
 *   the same mutex so frames are never interleaved with log output.
 */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "ca/common.h"
#include "ca_esp/ca_esp.h"
#include "driver/usb_serial_jtag.h"
#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_system.h"
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#define TAG "serial"
#define FRAME_CAP 8192

static svc_t *s_svc;
static engine_t *s_eng;
static sim_world_t *s_sim;
static svc_link_t *s_link;
static SemaphoreHandle_t s_wmu;

/* When no host reads the USB port (the normal case in a car), its TX buffer fills up.
 * Logs must then never block: they run with locks held (service, BLE) and a 50 ms
 * stall per line starved BLE responses. Logs are dropped, frames wait briefly. */
static void write_raw_ticks(const void *d, size_t n, TickType_t wait) {
    const uint8_t *p = d;
    while (n) {
        int w = usb_serial_jtag_write_bytes(p, n, wait);
        if (w <= 0) return; /* host not reading: drop */
        p += w;
        n -= (size_t)w;
    }
}

static void write_raw(const void *d, size_t n) { write_raw_ticks(d, n, 0); }

static int log_vprintf(const char *fmt, va_list ap) {
    char buf[256];
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    if (n <= 0) return n;
    /* never wait for the lock either: a frame being written must not stall a logger */
    if (s_wmu && xSemaphoreTake(s_wmu, 0) != pdTRUE) return n;
    write_raw(buf, (size_t)CA_MIN(n, (int)sizeof buf - 1));
    if (s_wmu) xSemaphoreGive(s_wmu);
    return n;
}

static void out(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    log_vprintf(fmt, ap);
    va_end(ap);
}

static int link_send(void *tctx, const uint8_t *rec, size_t len) {
    static uint8_t *tmp, *enc;
    if (!tmp) {
        tmp = ca_big_alloc(FRAME_CAP + 2);
        enc = ca_big_alloc(FRAME_CAP + FRAME_CAP / 254 + 8);
    }
    if (len > FRAME_CAP) return CA_ERR_NO_SPACE;
    memcpy(tmp, rec, len);
    uint16_t crc = ca_crc16_ccitt(rec, len, 0xFFFF);
    tmp[len] = (uint8_t)(crc >> 8);
    tmp[len + 1] = (uint8_t)crc;
    int n = ca_cobs_encode(tmp, len + 2, enc + 1, FRAME_CAP + FRAME_CAP / 254 + 6);
    if (n < 0) return CA_ERR_NO_SPACE;
    enc[0] = 0;
    enc[n + 1] = 0;
    xSemaphoreTake(s_wmu, portMAX_DELAY);
    write_raw_ticks(enc, (size_t)n + 2, pdMS_TO_TICKS(20));
    xSemaphoreGive(s_wmu);
    return CA_OK;
}

/* ---------------------------------------------------------------- console */
static void cmd_status(void) {
    char b[400];
    svc_status_line(s_svc, b, sizeof b);
    out("%s\n", b);
    const esp_app_desc_t *d = esp_app_get_description();
    out("fw %s (%s) running from %s, heap %u, psram %u\n", d->version, d->date, ca_esp_running_partition(),
        (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL), (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    if (s_sim) {
        sim_world_status(s_sim, b, sizeof b);
        out("sim: %s\n", b);
    }
}

static void console(char *line) {
    char cmd[24] = {0}, arg[48] = {0};
    sscanf(line, "%23s %47s", cmd, arg);
    if (!cmd[0]) return;
    if (!strcmp(cmd, "help")) {
        out("commands: status | mode <idle|pass|learn|scanner> | term [on|off|status] | pair [seconds] | clients |\n"
            "          log <e|w|i|d> | scenario <name> | scenarios | tool <script> | fault <spec> | reboot | factory-reset\n");
    } else if (!strcmp(cmd, "status")) {
        cmd_status();
    } else if (!strcmp(cmd, "mode")) {
        eng_mode_t m = !strcmp(arg, "pass") ? ENG_MODE_PASS_THROUGH : !strcmp(arg, "learn") ? ENG_MODE_LEARN
                     : !strcmp(arg, "scanner") ? ENG_MODE_SCANNER : ENG_MODE_IDLE;
        out("%s\n", ca_err_str(engine_set_mode(s_eng, m)));
    } else if (!strcmp(cmd, "term")) {
        if (!arg[0] || !strcmp(arg, "status")) {
            out("can2 termination: %s\n", ca_hal_get_can2_term() ? "on" : "off");
        } else if (!strcmp(arg, "on") || !strcmp(arg, "off")) {
            bool en = !strcmp(arg, "on");
            eng_bus_cfg_t c;
            if (engine_get_bus_cfg(s_eng, CA_BUS_TOOL, &c) == CA_OK) {
                c.termination = en;
                int r = engine_set_bus_cfg(s_eng, CA_BUS_TOOL, &c);
                if (r != CA_OK) out("%s\n", ca_err_str(r));
                else out("can2 termination: %s\n", ca_hal_get_can2_term() ? "on" : "off");
            } else {
                ca_hal_set_can2_term(en);
                out("can2 termination: %s\n", ca_hal_get_can2_term() ? "on" : "off");
            }
        } else {
            out("usage: term [on|off|status]\n");
        }
    } else if (!strcmp(cmd, "pair")) {
        svc_open_pairing(s_svc, arg[0] ? (uint32_t)atoi(arg) : 120);
    } else if (!strcmp(cmd, "clients")) {
        out("%d paired client(s)\n", svc_clients_count(s_svc));
    } else if (!strcmp(cmd, "log")) {
        int l = arg[0] == 'e' ? CA_LOG_ERROR : arg[0] == 'w' ? CA_LOG_WARN : arg[0] == 'd' ? CA_LOG_DEBUG : CA_LOG_INFO;
        ca_log_set_level(l);
    } else if (s_sim && !strcmp(cmd, "scenario")) {
        out("%s\n", ca_err_str(sim_world_set_scenario(s_sim, arg)));
    } else if (s_sim && !strcmp(cmd, "scenarios")) {
        size_t n;
        const sim_scenario_t *l = sim_scenario_list(&n);
        for (size_t i = 0; i < n; i++) out("  %-18s %s\n", l[i].name, l[i].desc);
    } else if (s_sim && !strcmp(cmd, "tool")) {
        for (int i = SIM_TOOL_READ_DTCS; i <= SIM_TOOL_OIL_RESET; i++)
            if (!strcmp(arg, sim_tool_script_name((sim_tool_script_t)i))) sim_world_tool_start(s_sim, (sim_tool_script_t)i, 200);
    } else if (s_sim && !strcmp(cmd, "fault")) {
        out("%s\n", ca_err_str(sim_world_fault(s_sim, arg)));
    } else if (!strcmp(cmd, "reboot")) {
        esp_restart();
    } else if (!strcmp(cmd, "factory-reset")) {
        nvs_flash_erase();
        esp_restart();
    } else {
        out("unknown command '%s' (help)\n", cmd);
    }
}

static void serial_task(void *arg) {
    static uint8_t frame[FRAME_CAP + 64], dec[FRAME_CAP + 64];
    char line[128];
    size_t fl = 0, ll = 0;
    bool in_frame = false;
    uint8_t buf[256];
    for (;;) {
        int n = usb_serial_jtag_read_bytes(buf, sizeof buf, pdMS_TO_TICKS(20));
        for (int i = 0; i < n; i++) {
            uint8_t b = buf[i];
            if (b == 0x00) {
                if (in_frame && fl) {
                    int k = ca_cobs_decode(frame, fl, dec, sizeof dec);
                    if (k > 2) {
                        uint16_t crc = (uint16_t)((dec[k - 2] << 8) | dec[k - 1]);
                        if (crc == ca_crc16_ccitt(dec, (size_t)k - 2, 0xFFFF)) svc_on_record(s_svc, s_link, dec, (size_t)k - 2);
                    }
                    in_frame = false;
                    fl = 0;
                } else {
                    in_frame = true;
                    fl = 0;
                }
                continue;
            }
            if (in_frame) {
                if (fl < sizeof frame) frame[fl++] = b;
                else in_frame = false, fl = 0;
            } else if (b == '\n' || b == '\r') {
                line[ll] = 0;
                if (ll) console(line);
                ll = 0;
            } else if (ll < sizeof line - 1 && b >= 0x20) {
                line[ll++] = (char)b;
            }
        }
    }
}

int ca_esp_serial_start(svc_t *svc, engine_t *eng, sim_world_t *sim) {
    s_svc = svc;
    s_eng = eng;
    s_sim = sim;
    s_wmu = xSemaphoreCreateMutex();
    usb_serial_jtag_driver_config_t c = {.rx_buffer_size = 4096, .tx_buffer_size = 4096};
    if (usb_serial_jtag_driver_install(&c) != ESP_OK) return CA_ERR_IO;
    esp_log_set_vprintf(log_vprintf);
    s_link = svc_link_open(svc, CA_T_SERIAL, link_send, NULL, FRAME_CAP);
    xTaskCreatePinnedToCore(serial_task, "serial", 6144, NULL, 7, NULL, 0);
    return CA_OK;
}
