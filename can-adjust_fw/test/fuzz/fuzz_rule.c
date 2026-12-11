/* libFuzzer: MITM RuleSet parser + engine rule validation and matching. */
#include <stdlib.h>
#include <string.h>

#include "ca/engine.h"
#include "ca/sim.h"
#include "canadjust.pb.h"
#include "pb_decode.h"

static engine_t *s_eng;
static sim_world_t s_world;
static uint64_t s_now = 1000000;

static int spi0(void *c, const uint8_t *tx, uint8_t *rx, size_t n) { return sim_world_spi(c, 0, tx, rx, n); }
static int spi1(void *c, const uint8_t *tx, uint8_t *rx, size_t n) { return sim_world_spi(c, 1, tx, rx, n); }

int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n) {
    if (!s_eng) {
        setenv("CA_QUIET", "1", 1);
        sim_world_init(&s_world, "silent", s_now);
        engine_cfg_t cfg = {0};
        cfg.spi[0] = (mcp_spi_t){spi0, &s_world};
        cfg.spi[1] = (mcp_spi_t){spi1, &s_world};
        for (int b = 0; b < CA_BUS_COUNT; b++) cfg.bus[b].nominal_bps = 500000;
        engine_create(&s_eng, &cfg);
        engine_set_mode(s_eng, ENG_MODE_PASS_THROUGH);
    }

    static canadjust_v1_RuleSet rs;
    static eng_rule_t rules[ENG_MAX_RULES];
    memset(&rs, 0, sizeof rs);
    pb_istream_t is = pb_istream_from_buffer(d, n);
    if (pb_decode(&is, canadjust_v1_RuleSet_fields, &rs)) {
        int count = (int)rs.rules_count;
        if (count > ENG_MAX_RULES) count = ENG_MAX_RULES;
        bool valid = true;
        for (int i = 0; i < count; i++) {
            const canadjust_v1_Rule *x = &rs.rules[i];
            if (x->payload_offset > 63 || x->payload_value > 255 || x->payload_mask > 255) {
                valid = false;
                break;
            }
            rules[i] = (eng_rule_t){
                .id = x->id,
                .dir = (uint8_t)x->dir,
                .action = (uint8_t)x->action,
                .enabled = x->enabled,
                .ext = x->ext,
                .can_id = x->can_id,
                .mask = x->mask,
                .match_payload = x->match_payload,
                .isotp_offset = x->isotp_offset,
                .payload_offset = (uint8_t)x->payload_offset,
                .payload_value = (uint8_t)x->payload_value,
                .payload_mask = (uint8_t)x->payload_mask,
                .hits = 0,
            };
        }
        if (valid) {
            (void)engine_set_rules(s_eng, (uint8_t)rs.default_action, rules, count);
            /* Exercise rule matching with a few synthetic frames if bytes remain. */
            if (n >= 10) {
                ca_frame_t f = {0};
                f.id = ((uint32_t)d[0] << 3) | (d[1] & 7);
                f.len = (uint8_t)(d[2] % 9);
                for (uint8_t i = 0; i < f.len && (size_t)(3 + i) < n; i++) f.data[i] = d[3 + i];
                (void)engine_send(s_eng, CA_BUS_VEHICLE, &f);
                s_now += 500;
                sim_world_advance(&s_world, s_now);
                engine_poll(s_eng, s_now);
            }
        }
    }
    return 0;
}
