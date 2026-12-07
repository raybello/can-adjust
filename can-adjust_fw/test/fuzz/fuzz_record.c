/* libFuzzer: unauthenticated protocol records must be rejected safely. */
#include <stdlib.h>
#include "ca/service.h"
#include "host_platform.h"
static svc_t *s;
static svc_link_t *l;
static engine_t *e;
static sim_world_t w;
static int sink(void *t, const uint8_t *r, size_t n) { (void)t; (void)r; (void)n; return 0; }
static int spi(void *c, const uint8_t *tx, uint8_t *rx, size_t n) { return sim_world_spi(c, 0, tx, rx, n); }
int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n) {
    if (!s) {
        setenv("CA_QUIET", "1", 1);
        static host_platform_t hp;
        host_platform_init(&hp, "/tmp/ca-fuzz", "fuzz");
        sim_world_init(&w, "silent", 0);
        engine_cfg_t c = {0};
        c.spi[0] = c.spi[1] = (mcp_spi_t){spi, &w};
        engine_create(&e, &c);
        s = svc_create(e, &hp.plat, &w);
        l = svc_link_open(s, CA_T_WS, sink, NULL, 1u << 20);
    }
    svc_on_record(s, l, d, n);
    return 0;
}
