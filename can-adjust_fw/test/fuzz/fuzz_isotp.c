/* libFuzzer: ISO-TP receiver fed arbitrary frames. */
#include "ca/isotp.h"
static int sink(void *c, const ca_frame_t *f) { (void)c; (void)f; return 0; }
int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n) {
    static uint8_t tx[4096], rx[8192];
    isotp_link_t l = {0};
    isotp_cfg_t cfg;
    isotp_cfg_default(&cfg, 0x7E0, 0x7E8, false);
    cfg.fd = n && (d[0] & 1);
    l.send = sink;
    isotp_init(&l, &cfg, tx, sizeof tx, rx, sizeof rx);
    uint64_t t = 0;
    for (size_t i = 0; i + 1 < n;) {
        ca_frame_t f = {0};
        f.id = 0x7E8;
        f.len = (uint8_t)(d[i++] % 65);
        f.flags = cfg.fd ? CA_F_FDF : 0;
        if (i + f.len > n) break;
        memcpy(f.data, d + i, f.len);
        i += f.len;
        isotp_on_frame(&l, &f, t += 1000);
        isotp_poll(&l, t);
    }
    return 0;
}
