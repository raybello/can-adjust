/*
 * can-adjust-sim: the complete device firmware core running natively, with the
 * MCP2518FD emulators and the simulated vehicle + scan tool, serving the
 * device protocol over WebSocket (ws://localhost:8730/v1) and advertising
 * _canadjust._tcp over mDNS (macOS). Apps connect to it exactly as to a real
 * device on Wi-Fi.
 *
 *   can-adjust-sim [--scenario idle] [--port 8730] [--data ./sim-data] [--quiet]
 * Console (stdin): help | status | mode <idle|pass|learn|scanner> | scenario <name> |
 *                  tool <script> | fault <spec> | pair [s] | quit
 */
#include <arpa/inet.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "ca/engine.h"
#include "ca/service.h"
#include "ca/sim.h"
#include "host_platform.h"
#include "ws_server.h"
#if CA_HAVE_DNSSD
#include <dns_sd.h>
#endif

#define TAG "main"

static volatile int g_quit;
static sim_world_t g_world;
static engine_t *g_eng;
static svc_t *g_svc;
static ws_server_t *g_ws;

static int spi0(void *ctx, const uint8_t *tx, uint8_t *rx, size_t n) { return sim_world_spi(ctx, 0, tx, rx, n); }
static int spi1(void *ctx, const uint8_t *tx, uint8_t *rx, size_t n) { return sim_world_spi(ctx, 1, tx, rx, n); }
static void pin_cb(void *ctx, int pb, bool lvl) {
    (void)ctx;
    if (lvl && g_eng && (pb & 1)) engine_notify_irq(g_eng, pb >> 1);
}

typedef struct {
    void *conn;
    svc_link_t *link;
} wsconn_t;

static int ws_link_send(void *tctx, const uint8_t *rec, size_t len) {
    wsconn_t *c = tctx;
    return ws_send(g_ws, c->conn, rec, len) ? CA_ERR_IO : CA_OK;
}
static void *on_open(void *ctx, void *conn) {
    (void)ctx;
    wsconn_t *c = calloc(1, sizeof *c);
    c->conn = conn;
    c->link = svc_link_open(g_svc, CA_T_WS, ws_link_send, c, 1u << 20);
    if (!c->link) {
        free(c);
        return NULL;
    }
    return c;
}
static void on_msg(void *ctx, void *user, const uint8_t *d, size_t n) {
    (void)ctx;
    wsconn_t *c = user;
    svc_on_record(g_svc, c->link, d, n);
}
static void on_close(void *ctx, void *user) {
    (void)ctx;
    wsconn_t *c = user;
    svc_link_close(g_svc, c->link);
    free(c);
}

static void console_line(char *line) {
    char cmd[32] = {0}, arg[64] = {0};
    sscanf(line, "%31s %63s", cmd, arg);
    if (!cmd[0]) return;
    if (!strcmp(cmd, "help")) {
        printf("status | mode <idle|pass|learn|scanner> | term [on|off|status] | scenario <name> | scenarios | tool <script> | fault <spec> | pair [s] | quit\n");
    } else if (!strcmp(cmd, "status")) {
        char b[512];
        svc_status_line(g_svc, b, sizeof b);
        printf("%s\n", b);
        sim_world_status(&g_world, b, sizeof b);
        printf("sim: %s\n", b);
    } else if (!strcmp(cmd, "mode")) {
        eng_mode_t m = !strcmp(arg, "pass") ? ENG_MODE_PASS_THROUGH : !strcmp(arg, "learn") ? ENG_MODE_LEARN
                     : !strcmp(arg, "scanner") ? ENG_MODE_SCANNER : ENG_MODE_IDLE;
        printf("%s\n", ca_err_str(engine_set_mode(g_eng, m)));
    } else if (!strcmp(cmd, "term")) {
        if (!arg[0] || !strcmp(arg, "status")) {
            printf("can2 termination: %s\n", ca_hal_get_can2_term() ? "on" : "off");
        } else if (!strcmp(arg, "on") || !strcmp(arg, "off")) {
            bool en = !strcmp(arg, "on");
            eng_bus_cfg_t c;
            if (engine_get_bus_cfg(g_eng, CA_BUS_TOOL, &c) == CA_OK) {
                c.termination = en;
                int r = engine_set_bus_cfg(g_eng, CA_BUS_TOOL, &c);
                if (r != CA_OK) printf("%s\n", ca_err_str(r));
                else printf("can2 termination: %s\n", ca_hal_get_can2_term() ? "on" : "off");
            } else {
                ca_hal_set_can2_term(en);
                printf("can2 termination: %s\n", ca_hal_get_can2_term() ? "on" : "off");
            }
        } else {
            printf("usage: term [on|off|status]\n");
        }
    } else if (!strcmp(cmd, "scenario")) {
        printf("%s\n", ca_err_str(sim_world_set_scenario(&g_world, arg)));
    } else if (!strcmp(cmd, "scenarios")) {
        size_t n;
        const sim_scenario_t *l = sim_scenario_list(&n);
        for (size_t i = 0; i < n; i++) printf("  %-18s %s\n", l[i].name, l[i].desc);
    } else if (!strcmp(cmd, "tool")) {
        for (int i = SIM_TOOL_READ_DTCS; i <= SIM_TOOL_OIL_RESET; i++)
            if (!strcmp(arg, sim_tool_script_name((sim_tool_script_t)i))) sim_world_tool_start(&g_world, (sim_tool_script_t)i, 200);
    } else if (!strcmp(cmd, "fault")) {
        printf("%s\n", ca_err_str(sim_world_fault(&g_world, arg)));
    } else if (!strcmp(cmd, "pair")) {
        svc_open_pairing(g_svc, arg[0] ? (uint32_t)atoi(arg) : 120);
    } else if (!strcmp(cmd, "quit") || !strcmp(cmd, "exit")) {
        g_quit = 1;
    } else {
        printf("unknown command (help)\n");
    }
    fflush(stdout);
}

static void on_sig(int s) {
    (void)s;
    g_quit = 1;
}

int main(int argc, char **argv) {
    const char *scenario = "idle", *data = "./sim-data";
    int port = 8730;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--scenario") && i + 1 < argc) scenario = argv[++i];
        else if (!strcmp(argv[i], "--port") && i + 1 < argc) port = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--data") && i + 1 < argc) data = argv[++i];
        else if (!strcmp(argv[i], "--quiet")) setenv("CA_QUIET", "1", 1);
        else if (!strcmp(argv[i], "--help")) {
            printf("usage: %s [--scenario NAME] [--port N] [--data DIR] [--quiet]\n", argv[0]);
            return 0;
        }
    }
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    signal(SIGPIPE, SIG_IGN);

    uint64_t now = ca_now_us();
    if (sim_world_init(&g_world, scenario, now)) {
        fprintf(stderr, "unknown scenario '%s'\n", scenario);
        return 2;
    }
    sim_world_set_pin_cb(&g_world, pin_cb, NULL);
    engine_cfg_t ec = {0};
    ec.spi[0] = (mcp_spi_t){spi0, &g_world};
    ec.spi[1] = (mcp_spi_t){spi1, &g_world};
    for (int b = 0; b < 2; b++) {
        ec.bus[b].nominal_bps = 500000;
        ec.bus[b].auto_baud = true;
        ec.bus[b].termination = (b == CA_BUS_TOOL);
    }
    ec.auto_pass = true;
    if (engine_create(&g_eng, &ec)) return 1;
    static host_platform_t hp;
    host_platform_init(&hp, data, "host");
    g_svc = svc_create(g_eng, &hp.plat, &g_world);
    if (!g_svc) return 1;
    ws_callbacks_t cb = {NULL, on_open, on_msg, on_close};
    g_ws = ws_server_start((uint16_t)port, "/v1", &cb);
    if (!g_ws) return 1;
#if CA_HAVE_DNSSD
    DNSServiceRef sd = NULL;
    char txt[64];
    int tl = snprintf(txt + 1, sizeof txt - 1, "id=%s", hp.plat.device_id);
    txt[0] = (char)tl;
    if (DNSServiceRegister(&sd, 0, 0, hp.plat.device_id, "_canadjust._tcp", NULL, NULL, htons((uint16_t)port),
                           (uint16_t)(tl + 1), txt, NULL, NULL) == kDNSServiceErr_NoError)
        CA_LOGI(TAG, "mDNS: %s._canadjust._tcp", hp.plat.device_id);
#endif
    CA_LOGI(TAG, "can-adjust-sim %s ready: scenario '%s', device %s, ws://localhost:%d/v1 (type 'help')", CA_FW_VERSION,
            scenario, hp.plat.device_id, port);

    fcntl(0, F_SETFL, fcntl(0, F_GETFL, 0) | O_NONBLOCK);
    char line[256];
    size_t ll = 0;
    uint64_t next_svc = 0;
    while (!g_quit) {
        now = ca_now_us();
        sim_world_advance(&g_world, now);
        engine_poll(g_eng, now);
        if (now >= next_svc) {
            svc_poll(g_svc, now);
            next_svc = now + 5000;
        }
        ws_server_poll(g_ws, 1);
        char ch;
        while (read(0, &ch, 1) == 1) {
            if (ch == '\n' || ll == sizeof line - 1) {
                line[ll] = 0;
                console_line(line);
                ll = 0;
            } else {
                line[ll++] = ch;
            }
        }
    }
    CA_LOGI(TAG, "shutting down");
#if CA_HAVE_DNSSD
    if (sd) DNSServiceRefDeallocate(sd);
#endif
    ws_server_stop(g_ws);
    svc_destroy(g_svc);
    engine_destroy(g_eng);
    sim_world_deinit(&g_world);
    return 0;
}
