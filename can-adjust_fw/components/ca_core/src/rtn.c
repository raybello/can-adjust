#include <stdio.h>
#include <stdlib.h>

#include "ca/rtn.h"

#define TAG "rtn"
#define MAX_STEPS_PER_POLL 64
#define MAX_TOTAL_STEPS 200000

/* operand length per opcode (-1 = variable) */
static int op_len(uint8_t op) {
    switch (op) {
    case RTN_OP_SEND_RAW: return 7;
    case RTN_OP_REQ: return 19;
    case RTN_OP_WAIT: return 4;
    case RTN_OP_TP_START: return 7;
    case RTN_OP_TP_STOP: return 0;
    case RTN_OP_PROMPT: return -1;
    case RTN_OP_CAPTURE: return 4;
    case RTN_OP_JUMP: return 2;
    case RTN_OP_JUMP_IF: return 8;
    case RTN_OP_SET: return 5;
    case RTN_OP_ADD: return 5;
    case RTN_OP_PROGRESS: return 3;
    case RTN_OP_RESULT: return 3;
    case RTN_OP_EXPECT: return 4;
    case RTN_OP_REPLAY: return 2;
    case RTN_OP_CLEANUP: return 9;
    case RTN_OP_SECURITY_GATE: return 2;
    default: return -2;
    }
}

const char *rtn_result_str(rtn_result_t r) {
    switch (r) {
    case RTN_RES_OK: return "completed";
    case RTN_RES_FAILED: return "failed";
    case RTN_RES_ABORTED: return "aborted";
    case RTN_RES_SECURITY: return "stopped: security access required";
    case RTN_RES_PRECONDITION: return "precondition not met";
    case RTN_RES_TIMEOUT: return "no response from module";
    case RTN_RES_NRC: return "module rejected request";
    case RTN_RES_INVALID: return "invalid routine";
    default: return "?";
    }
}

/* ---------------------------------------------------------------- image */
const uint8_t *rtn_pool(const uint8_t *img, const rtn_info_t *info, uint16_t ref, uint16_t *len) {
    if (ref == RTN_REF_NONE || (uint32_t)ref + 2u > info->pool_len) return NULL;
    const uint8_t *p = img + info->pool_off + ref;
    uint16_t n = ca_rd_u16le(p);
    if ((uint32_t)ref + 2u + n > info->pool_len) return NULL;
    if (len) *len = n;
    return p + 2;
}

void rtn_pool_str(const uint8_t *img, const rtn_info_t *info, uint16_t ref, char *out, size_t cap) {
    uint16_t n = 0;
    const uint8_t *p = rtn_pool(img, info, ref, &n);
    if (!cap) return;
    if (!p) {
        out[0] = 0;
        return;
    }
    size_t k = CA_MIN((size_t)n, cap - 1);
    memcpy(out, p, k);
    out[k] = 0;
}

void rtn_seal(uint8_t *img, uint32_t len) {
    ca_wr_u32le(img + 60, 0);
    ca_wr_u32le(img + 60, ca_crc32(img, len));
}

static bool ref_ok(const rtn_info_t *in, const uint8_t *img, uint16_t ref, bool optional) {
    if (ref == RTN_REF_NONE) return optional;
    return rtn_pool(img, in, ref, NULL) != NULL;
}

int rtn_validate(const uint8_t *img, uint32_t len, rtn_info_t *in) {
    if (!img || len < RTN_HDR_SIZE || len > RTN_MAX_IMAGE) return CA_ERR_INVALID;
    if (memcmp(img, RTN_MAGIC, 4) || ca_rd_u16le(img + 4) != RTN_VERSION || ca_rd_u16le(img + 6) != RTN_HDR_SIZE)
        return CA_ERR_INVALID;
    uint32_t crc = ca_rd_u32le(img + 60);
    uint8_t tmp[4] = {0};
    /* crc over image with crc field zeroed, computed without copying */
    uint32_t c = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < len; i++) {
        uint8_t b = (i >= 60 && i < 64) ? tmp[i - 60] : img[i];
        c ^= b;
        for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    if (~c != crc) return CA_ERR_CRC;
    memset(in, 0, sizeof *in);
    in->flags = ca_rd_u32le(img + 8);
    memcpy(in->uuid, img + 12, 16);
    in->system = img[28];
    in->bus = img[29];
    in->max_runtime_s = ca_rd_u16le(img + 30);
    in->code_off = ca_rd_u32le(img + 32);
    in->code_len = ca_rd_u32le(img + 36);
    in->pool_off = ca_rd_u32le(img + 40);
    in->pool_len = ca_rd_u32le(img + 44);
    in->name_ref = ca_rd_u16le(img + 48);
    in->vin_ref = ca_rd_u16le(img + 50);
    in->n_vars = ca_rd_u16le(img + 52);
    if (in->system > RTN_SYS_OTHER || in->bus > 1 || in->n_vars > RTN_VARS) return CA_ERR_INVALID;
    if (in->code_off < RTN_HDR_SIZE || in->code_off > len || in->code_len > len - in->code_off) return CA_ERR_INVALID;
    if (in->pool_off < RTN_HDR_SIZE || in->pool_off > len || in->pool_len > len - in->pool_off) return CA_ERR_INVALID;
    if (in->code_len == 0 || in->pool_len > 0xFFFE) return CA_ERR_INVALID;
    if (!ref_ok(in, img, in->name_ref, false) || !ref_ok(in, img, in->vin_ref, true)) return CA_ERR_INVALID;

    /* pass 1: instruction boundaries; pass 2: operands */
    const uint8_t *code = img + in->code_off;
    uint8_t *starts = calloc(in->code_len, 1);
    if (!starts) return CA_ERR_NO_SPACE;
    int r = CA_OK;
    for (uint32_t pc = 0; pc < in->code_len;) {
        if (pc + 2 > in->code_len) { r = CA_ERR_INVALID; break; }
        uint8_t op = code[pc], n = code[pc + 1];
        int want = op_len(op);
        if (want == -2 || (want >= 0 && n != want) || pc + 2u + n > in->code_len) { r = CA_ERR_INVALID; break; }
        if (op == RTN_OP_PROMPT && (n < 4 || n != 4 + 2 * code[pc + 5] || code[pc + 5] > 4)) { r = CA_ERR_INVALID; break; }
        starts[pc] = 1;
        pc += 2u + n;
    }
    for (uint32_t pc = 0; r == CA_OK && pc < in->code_len; pc += 2u + code[pc + 1]) {
        const uint8_t *o = code + pc + 2;
        uint16_t tgt = RTN_REF_NONE;
        bool ok = true;
        switch (code[pc]) {
        case RTN_OP_SEND_RAW: ok = ref_ok(in, img, ca_rd_u16le(o + 5), false); break;
        case RTN_OP_REQ:
            ok = ref_ok(in, img, ca_rd_u16le(o + 9), false) && ref_ok(in, img, ca_rd_u16le(o + 11), true);
            tgt = ca_rd_u16le(o + 15);
            break;
        case RTN_OP_PROMPT:
            ok = ref_ok(in, img, ca_rd_u16le(o), false) && (o[2] == 0xFF || o[2] < RTN_VARS);
            for (int i = 0; ok && i < o[3]; i++) ok = ref_ok(in, img, ca_rd_u16le(o + 4 + 2 * i), false);
            break;
        case RTN_OP_CAPTURE: ok = o[0] < RTN_VARS && o[3] <= RTN_VAR_SIZE; break;
        case RTN_OP_JUMP: tgt = ca_rd_u16le(o); if (tgt == RTN_REF_NONE) ok = false; break;
        case RTN_OP_JUMP_IF: ok = o[0] < RTN_VARS && o[1] <= 3; tgt = ca_rd_u16le(o + 6); if (tgt == RTN_REF_NONE) ok = false; break;
        case RTN_OP_SET:
        case RTN_OP_ADD: ok = o[0] < RTN_VARS; break;
        case RTN_OP_PROGRESS: ok = o[0] <= 100 && ref_ok(in, img, ca_rd_u16le(o + 1), true); break;
        case RTN_OP_RESULT: ok = o[0] <= 1 && ref_ok(in, img, ca_rd_u16le(o + 1), true); break;
        case RTN_OP_EXPECT: ok = ref_ok(in, img, ca_rd_u16le(o), false); tgt = ca_rd_u16le(o + 2); break;
        case RTN_OP_REPLAY: ok = ref_ok(in, img, ca_rd_u16le(o), false); break;
        case RTN_OP_SECURITY_GATE: ok = ref_ok(in, img, ca_rd_u16le(o), true); break;
        default: break;
        }
        /* a target equal to code_len means "finish" (the VM completes at the end of code) */
        if (ok && tgt != RTN_REF_NONE) ok = tgt == in->code_len || (tgt < in->code_len && starts[tgt]);
        if (!ok) r = CA_ERR_INVALID;
    }
    free(starts);
    return r;
}

/* ---------------------------------------------------------------- vm */
void rtn_vm_init(rtn_vm_t *vm, diag_client_t *dc) {
    memset(vm, 0, sizeof *vm);
    vm->dc = dc;
}

void rtn_vm_free(rtn_vm_t *vm) {
    ca_big_free(vm->img);
    vm->img = NULL;
}

bool rtn_vm_active(const rtn_vm_t *vm) { return vm->state == RTN_ST_RUNNING || vm->state == RTN_ST_PROMPT; }

static void emit(rtn_vm_t *vm, const char **choices, int nch) {
    if (!vm->on_event) return;
    rtn_event_t ev;
    memset(&ev, 0, sizeof ev);
    ev.state = vm->state;
    ev.step = vm->pc;
    ev.progress = vm->progress;
    snprintf(ev.text, sizeof ev.text, "%s", vm->text);
    ev.result = vm->result;
    ev.nrc = vm->nrc;
    for (int i = 0; i < nch && i < 4; i++) snprintf(ev.choices[i], sizeof ev.choices[i], "%s", choices[i]);
    ev.n_choices = (uint8_t)nch;
    vm->on_event(vm->ctx, &ev);
}

static uint32_t var_u32(const rtn_vm_t *vm, uint8_t v) {
    uint32_t x = 0;
    for (int i = 0; i < CA_MIN(vm->var_len[v], 4); i++) x = (x << 8) | vm->vars[v][i];
    return x;
}

static void set_u32(rtn_vm_t *vm, uint8_t v, uint32_t x) {
    vm->vars[v][0] = (uint8_t)(x >> 24);
    vm->vars[v][1] = (uint8_t)(x >> 16);
    vm->vars[v][2] = (uint8_t)(x >> 8);
    vm->vars[v][3] = (uint8_t)x;
    vm->var_len[v] = 4;
}

static void begin_cleanup(rtn_vm_t *vm, rtn_result_t res, const char *why) {
    if (vm->phase == 2) return;
    vm->phase = 2;
    vm->result = res;
    if (why && *why) snprintf(vm->text, sizeof vm->text, "%s", why);
    vm->waiting_diag = vm->waiting_time = vm->waiting_input = false;
    vm->rp = NULL;
    diag_tester_present(vm->dc, false, 0, false, 0, false);
    if (diag_busy(vm->dc)) diag_abort(vm->dc);
    /* return every touched module to the default session (fire and forget) */
    for (int i = 0; i < vm->n_cleanup; i++) {
        ca_frame_t f = {0};
        f.id = vm->cleanup[i].tx;
        if (vm->cleanup[i].ext) f.flags |= CA_F_EXT;
        f.len = 8;
        memset(f.data, 0xCC, 8);
        f.data[0] = 0x02;
        f.data[1] = 0x10;
        f.data[2] = 0x01;
        if (vm->send_raw) vm->send_raw(vm->ctx, &f);
    }
    vm->state = res == RTN_RES_OK ? RTN_ST_DONE : res == RTN_RES_ABORTED ? RTN_ST_ABORTED : RTN_ST_FAILED;
    if (res == RTN_RES_OK) vm->progress = 100;
    CA_LOGI(TAG, "routine %s (%s)", rtn_result_str(res), vm->text);
    emit(vm, NULL, 0);
}

int rtn_vm_start(rtn_vm_t *vm, const uint8_t *img, uint32_t len, uint64_t now) {
    if (rtn_vm_active(vm)) return CA_ERR_BUSY;
    rtn_info_t info;
    int r = rtn_validate(img, len, &info);
    if (r) return r;
    if (vm->vin_check && info.vin_ref != RTN_REF_NONE) {
        char pat[32];
        rtn_pool_str(img, &info, info.vin_ref, pat, sizeof pat);
        size_t pl = strlen(pat);
        for (size_t i = 0; i < pl && i < 17; i++)
            if (pat[i] != '*' && pat[i] != '?' && pat[i] != vm->vin[i]) return CA_ERR_STATE;
    }
    rtn_vm_free(vm);
    vm->img = ca_big_alloc(len);
    if (!vm->img) return CA_ERR_NO_SPACE;
    memcpy(vm->img, img, len);
    vm->img_len = len;
    vm->info = info;
    vm->pc = 0;
    vm->phase = 0;
    vm->pre_step = 0;
    vm->pre_recheck = false;
    vm->next_pre_check = 0;
    vm->waiting_diag = vm->waiting_time = vm->waiting_input = false;
    vm->started = now;
    vm->deadline = now + (uint64_t)(info.max_runtime_s ? info.max_runtime_s : 600) * 1000000u;
    memset(vm->vars, 0, sizeof vm->vars);
    memset(vm->var_len, 0, sizeof vm->var_len);
    vm->n_cleanup = 0;
    vm->last_len = 0;
    vm->result = RTN_RES_OK;
    vm->nrc = 0;
    vm->progress = 0;
    vm->steps_executed = 0;
    rtn_pool_str(vm->img, &vm->info, info.name_ref, vm->text, sizeof vm->text);
    vm->state = RTN_ST_RUNNING;
    emit(vm, NULL, 0);
    return CA_OK;
}

void rtn_vm_abort_reason(rtn_vm_t *vm, const char *reason) {
    if (rtn_vm_active(vm)) begin_cleanup(vm, RTN_RES_ABORTED, (reason && *reason) ? reason : "aborted by user");
}

void rtn_vm_abort(rtn_vm_t *vm) {
    rtn_vm_abort_reason(vm, "aborted by user");
}

int rtn_vm_input(rtn_vm_t *vm, uint32_t choice) {
    if (vm->state != RTN_ST_PROMPT) return CA_ERR_STATE;
    if (vm->prompt_var != 0xFF) set_u32(vm, vm->prompt_var, choice);
    vm->waiting_input = false;
    vm->state = RTN_ST_RUNNING;
    vm->pc += 2u + vm->img[vm->info.code_off + vm->pc + 1];
    emit(vm, NULL, 0);
    return CA_OK;
}

void rtn_vm_on_diag_done(rtn_vm_t *vm, int status) {
    if (!vm->waiting_diag) return;
    vm->waiting_diag = false;
    vm->diag_status = status;
    vm->req_done = (vm->phase == 1 && !vm->pre_recheck);
    vm->last_len = 0;
    if (status == CA_OK) {
        uint32_t n = 0;
        const uint8_t *d = diag_resp_data(vm->dc, 0, &n, NULL);
        if (d) {
            vm->last_len = CA_MIN(n, (uint32_t)sizeof vm->last_rsp);
            memcpy(vm->last_rsp, d, vm->last_len);
        }
    }
}

static bool pattern_match(const rtn_vm_t *vm, uint16_t ref) {
    uint16_t n = 0;
    const uint8_t *p = rtn_pool(vm->img, &vm->info, ref, &n);
    if (!p || (n & 1)) return false;
    uint16_t plen = n / 2;
    if (vm->last_len < plen) return false;
    for (uint16_t i = 0; i < plen; i++)
        if ((vm->last_rsp[i] ^ p[i]) & p[plen + i]) return false;
    return true;
}

/* Expand a template blob into out; returns length or -1. */
static int expand(const rtn_vm_t *vm, const uint8_t *t, uint16_t n, uint8_t *out, uint32_t cap) {
    uint32_t o = 0;
    for (uint16_t i = 0; i < n;) {
        uint8_t kind = t[i++];
        if (kind == 0) {
            if (i >= n) return -1;
            uint8_t k = t[i++];
            if (i + k > n || o + k > cap) return -1;
            memcpy(out + o, t + i, k);
            o += k;
            i = (uint16_t)(i + k);
        } else if (kind == 1) {
            if (i + 3 > n) return -1;
            uint8_t v = t[i], off = t[i + 1], k = t[i + 2];
            i = (uint16_t)(i + 3);
            if (v >= RTN_VARS || off + k > RTN_VAR_SIZE || o + k > cap) return -1;
            memcpy(out + o, vm->vars[v] + off, k);
            o += k;
        } else {
            return -1;
        }
    }
    return (int)o;
}

static void exec_req_result(rtn_vm_t *vm) {
    const uint8_t *o = vm->img + vm->info.code_off + vm->pc + 2;
    uint32_t next = vm->pc + 2u + vm->img[vm->info.code_off + vm->pc + 1];
    bool failed = false;
    rtn_result_t why = RTN_RES_FAILED;
    if (vm->diag_status != CA_OK) {
        failed = true;
        why = RTN_RES_TIMEOUT;
        snprintf(vm->text, sizeof vm->text, "no response from module 0x%X", (unsigned)ca_rd_u32le(o + 4));
    } else if (vm->last_len >= 3 && vm->last_rsp[0] == 0x7F) {
        vm->nrc = vm->last_rsp[2];
        if (!(vm->req_flags & RTN_REQ_ALLOW_NRC)) {
            failed = true;
            why = RTN_RES_NRC;
            snprintf(vm->text, sizeof vm->text, "module rejected 0x%02X: %s (NRC 0x%02X)", vm->last_rsp[1],
                     diag_nrc_str(vm->nrc), vm->nrc);
        }
    } else if (vm->req_expect != RTN_REF_NONE && !pattern_match(vm, vm->req_expect)) {
        failed = true;
        snprintf(vm->text, sizeof vm->text, "unexpected response");
    }
    if (!failed) {
        vm->pc = next;
        return;
    }
    if (vm->req_fail != RTN_REF_NONE) {
        vm->pc = vm->req_fail;
        return;
    }
    begin_cleanup(vm, why, NULL);
}

static void step(rtn_vm_t *vm, uint64_t now) {
    const uint8_t *code = vm->img + vm->info.code_off;
    if (vm->pc >= vm->info.code_len) {
        snprintf(vm->text, sizeof vm->text, "completed");
        begin_cleanup(vm, RTN_RES_OK, NULL);
        return;
    }
    uint8_t op = code[vm->pc], n = code[vm->pc + 1];
    const uint8_t *o = code + vm->pc + 2;
    uint32_t next = vm->pc + 2u + n;
    vm->steps_executed++;
    switch (op) {
    case RTN_OP_SEND_RAW: {
        uint16_t len = 0;
        const uint8_t *d = rtn_pool(vm->img, &vm->info, ca_rd_u16le(o + 5), &len);
        ca_frame_t f = {0};
        f.id = ca_rd_u32le(o);
        if (o[4] & 1) f.flags |= CA_F_EXT;
        if (o[4] & 2) f.flags |= CA_F_FDF;
        if (o[4] & 4) f.flags |= CA_F_BRS;
        f.len = (uint8_t)CA_MIN(len, (f.flags & CA_F_FDF) ? 64 : 8);
        memcpy(f.data, d, f.len);
        if (vm->send_raw) vm->send_raw(vm->ctx, &f);
        vm->pc = next;
        break;
    }
    case RTN_OP_REQ: {
        uint32_t tx = ca_rd_u32le(o), rx = ca_rd_u32le(o + 4);
        uint8_t fl = o[8];
        uint16_t len = 0;
        const uint8_t *p = rtn_pool(vm->img, &vm->info, ca_rd_u16le(o + 9), &len);
        uint8_t buf[DIAG_MSG_MAX];
        int plen = len;
        if (fl & RTN_REQ_TEMPLATE) {
            plen = expand(vm, p, len, buf, sizeof buf);
            if (plen <= 0) {
                begin_cleanup(vm, RTN_RES_INVALID, "bad template");
                return;
            }
            p = buf;
        }
        if (plen > 0 && p[0] == 0x27) {
            /* SecurityAccess can never be replayed verbatim: the seed changes every time */
            begin_cleanup(vm, RTN_RES_SECURITY,
                          "this step needs SecurityAccess (0x27); the seed changes every time, so it cannot be replayed");
            return;
        }
        /* Auto-register physical target for guaranteed 0x10 01 cleanup on exit/abort/disconnect. */
        if (!(fl & RTN_REQ_FUNCTIONAL)) {
            bool ext = (fl & RTN_REQ_EXT) != 0;
            bool seen = false;
            for (int ci = 0; ci < vm->n_cleanup; ci++) {
                if (vm->cleanup[ci].tx == tx && vm->cleanup[ci].ext == ext) {
                    seen = true;
                    break;
                }
            }
            if (!seen && vm->n_cleanup < 4) {
                vm->cleanup[vm->n_cleanup].tx = tx;
                vm->cleanup[vm->n_cleanup].rx = rx;
                vm->cleanup[vm->n_cleanup].ext = ext;
                vm->n_cleanup++;
            }
        }
        vm->req_flags = fl;
        vm->req_expect = ca_rd_u16le(o + 11);
        vm->req_fail = ca_rd_u16le(o + 15);
        uint16_t tmo = ca_rd_u16le(o + 13);
        vm->dc->p2_ms = tmo ? tmo : 150;
        int r = (fl & RTN_REQ_FUNCTIONAL) ? diag_request_func(vm->dc, fl & RTN_REQ_EXT, p, (uint32_t)plen)
                                          : diag_request_phys(vm->dc, tx, rx, fl & RTN_REQ_EXT, p, (uint32_t)plen);
        if (r == CA_ERR_BUSY) return; /* retry on next poll */
        if (r) {
            begin_cleanup(vm, RTN_RES_FAILED, "request could not be sent");
            return;
        }
        vm->waiting_diag = true;
        break;
    }
    case RTN_OP_WAIT:
        vm->wake_at = now + (uint64_t)ca_rd_u32le(o) * 1000u;
        vm->waiting_time = true;
        vm->pc = next;
        break;
    case RTN_OP_TP_START:
        diag_tester_present(vm->dc, true, ca_rd_u32le(o), o[4] & 1, ca_rd_u16le(o + 5), (o[4] & 2) != 0);
        vm->pc = next;
        break;
    case RTN_OP_TP_STOP:
        diag_tester_present(vm->dc, false, 0, false, 0, false);
        vm->pc = next;
        break;
    case RTN_OP_PROMPT: {
        rtn_pool_str(vm->img, &vm->info, ca_rd_u16le(o), vm->text, sizeof vm->text);
        vm->prompt_var = o[2];
        char ch[4][24];
        const char *chp[4];
        int nch = o[3];
        for (int i = 0; i < nch; i++) {
            rtn_pool_str(vm->img, &vm->info, ca_rd_u16le(o + 4 + 2 * i), ch[i], sizeof ch[i]);
            chp[i] = ch[i];
        }
        if (nch == 0) {
            ch[0][0] = 0;
            snprintf(ch[0], sizeof ch[0], "Continue");
            chp[0] = ch[0];
            nch = 1;
        }
        vm->state = RTN_ST_PROMPT;
        vm->waiting_input = true;
        emit(vm, chp, nch);
        break;
    }
    case RTN_OP_CAPTURE: {
        uint8_t v = o[0], k = o[3];
        uint16_t off = ca_rd_u16le(o + 1);
        if ((uint32_t)off + k > vm->last_len) {
            begin_cleanup(vm, RTN_RES_FAILED, "response shorter than expected");
            return;
        }
        memcpy(vm->vars[v], vm->last_rsp + off, k);
        vm->var_len[v] = k;
        vm->pc = next;
        break;
    }
    case RTN_OP_JUMP: vm->pc = ca_rd_u16le(o); break;
    case RTN_OP_JUMP_IF: {
        uint32_t a = var_u32(vm, o[0]), b = ca_rd_u32le(o + 2);
        bool c = o[1] == 0 ? a == b : o[1] == 1 ? a != b : o[1] == 2 ? a < b : a > b;
        vm->pc = c ? ca_rd_u16le(o + 6) : next;
        break;
    }
    case RTN_OP_SET: set_u32(vm, o[0], ca_rd_u32le(o + 1)); vm->pc = next; break;
    case RTN_OP_ADD: set_u32(vm, o[0], var_u32(vm, o[0]) + ca_rd_u32le(o + 1)); vm->pc = next; break;
    case RTN_OP_PROGRESS:
        vm->progress = o[0];
        rtn_pool_str(vm->img, &vm->info, ca_rd_u16le(o + 1), vm->text, sizeof vm->text);
        emit(vm, NULL, 0);
        vm->pc = next;
        break;
    case RTN_OP_RESULT:
        rtn_pool_str(vm->img, &vm->info, ca_rd_u16le(o + 1), vm->text, sizeof vm->text);
        begin_cleanup(vm, o[0] == 0 ? RTN_RES_OK : RTN_RES_FAILED, NULL);
        break;
    case RTN_OP_EXPECT:
        vm->pc = pattern_match(vm, ca_rd_u16le(o)) ? next : ca_rd_u16le(o + 2);
        if (vm->pc == RTN_REF_NONE) begin_cleanup(vm, RTN_RES_FAILED, "unexpected response");
        break;
    case RTN_OP_REPLAY: {
        uint16_t rl = 0;
        vm->rp = rtn_pool(vm->img, &vm->info, ca_rd_u16le(o), &rl);
        vm->rp_len = rl;
        vm->rp_off = 0;
        vm->wake_at = now;
        vm->pc = next;
        break;
    }
    case RTN_OP_CLEANUP:
        if (vm->n_cleanup < 4) {
            vm->cleanup[vm->n_cleanup].tx = ca_rd_u32le(o);
            vm->cleanup[vm->n_cleanup].rx = ca_rd_u32le(o + 4);
            vm->cleanup[vm->n_cleanup].ext = o[8] & 1;
            vm->n_cleanup++;
        }
        vm->pc = next;
        break;
    case RTN_OP_SECURITY_GATE:
        rtn_pool_str(vm->img, &vm->info, ca_rd_u16le(o), vm->text, sizeof vm->text);
        if (!vm->text[0])
            snprintf(vm->text, sizeof vm->text, "this function needs SecurityAccess (0x27), which cannot be replayed");
        begin_cleanup(vm, RTN_RES_SECURITY, NULL);
        break;
    default: begin_cleanup(vm, RTN_RES_INVALID, "bad opcode"); break;
    }
}

static bool needs_preconditions(uint32_t f) {
    return (f & (RTN_FLAG_REQUIRE_STATIONARY | RTN_FLAG_REQUIRE_ENGINE_OFF | RTN_FLAG_REQUIRE_ENGINE_ON)) != 0;
}

static bool eval_preconditions(rtn_vm_t *vm) {
    uint32_t f = vm->info.flags;
    bool need_speed = f & RTN_FLAG_REQUIRE_STATIONARY;
    uint32_t n = 0;
    const uint8_t *d = diag_resp_data(vm->dc, 0, &n, NULL);
    const uint8_t *spd = NULL, *rpm = NULL;
    uint32_t k;
    if (vm->diag_status == CA_OK && d) {
        spd = diag_parse_pid(d, n, 0x0D, &k);
        rpm = diag_parse_pid(d, n, 0x0C, &k);
    }
    if (need_speed && (!spd || spd[0] != 0)) {
        begin_cleanup(vm, RTN_RES_PRECONDITION, spd ? "vehicle must be stationary" : "could not confirm vehicle is stationary");
        return false;
    }
    uint32_t r = rpm ? (uint32_t)((rpm[0] << 8) | rpm[1]) / 4u : 0xFFFFFFFFu;
    if ((f & RTN_FLAG_REQUIRE_ENGINE_OFF) && rpm && r > 0) {
        begin_cleanup(vm, RTN_RES_PRECONDITION, "engine must be off (ignition on)");
        return false;
    }
    if ((f & RTN_FLAG_REQUIRE_ENGINE_ON) && (!rpm || r < 300)) {
        begin_cleanup(vm, RTN_RES_PRECONDITION, "engine must be running");
        return false;
    }
    return true;
}

/* Preconditions: read speed (01 0D) and RPM (01 0C) via functional OBD request. */
static void preconditions(rtn_vm_t *vm, uint64_t now) {
    uint32_t f = vm->info.flags;
    if (vm->pre_step == 0) {
        if (!needs_preconditions(f)) {
            vm->phase = 1;
            return;
        }
        uint8_t q[3] = {0x01, 0x0D, 0x0C};
        int r = diag_request_func(vm->dc, false, q, 3);
        if (r == CA_ERR_BUSY) return;
        vm->waiting_diag = true;
        vm->pre_step = 1;
        snprintf(vm->text, sizeof vm->text, "checking vehicle state");
        return;
    }
    if (!eval_preconditions(vm)) return;
    vm->phase = 1;
    vm->next_pre_check = now + 1000000u; /* re-check live preconditions every 1 s during run */
}

static uint64_t replay_poll(rtn_vm_t *vm, uint64_t now) {
    while (vm->rp && vm->rp_off + 10 <= vm->rp_len) {
        const uint8_t *r = vm->rp + vm->rp_off;
        uint32_t dt = ca_rd_u32le(r);
        if (now < vm->wake_at + dt) return vm->wake_at + dt;
        uint8_t len = r[9];
        if (vm->rp_off + 10u + len > vm->rp_len || len > 64) break;
        ca_frame_t f = {0};
        f.id = ca_rd_u32le(r + 4);
        uint8_t fl = r[8];
        if (fl & 1) f.flags |= CA_F_EXT;
        if (fl & 2) f.flags |= CA_F_FDF;
        if (fl & 4) f.flags |= CA_F_BRS;
        f.len = len;
        memcpy(f.data, r + 10, len);
        if (vm->send_raw && vm->send_raw(vm->ctx, &f) == CA_ERR_AGAIN) return now + 200;
        vm->wake_at += dt;
        vm->rp_off += 10u + len;
    }
    vm->rp = NULL;
    return now;
}

uint64_t rtn_vm_poll(rtn_vm_t *vm, uint64_t now) {
    if (!rtn_vm_active(vm)) return UINT64_MAX;
    if (now >= vm->deadline) {
        begin_cleanup(vm, RTN_RES_TIMEOUT, "routine exceeded its maximum run time");
        return UINT64_MAX;
    }
    for (int i = 0; i < MAX_STEPS_PER_POLL && rtn_vm_active(vm); i++) {
        if (vm->waiting_diag) return CA_MIN(vm->deadline, now + 1000);
        if (vm->pre_recheck) {
            vm->pre_recheck = false;
            if (!eval_preconditions(vm)) return UINT64_MAX;
            vm->next_pre_check = now + 1000000u;
        }
        /* Live precondition re-check during run (including while waiting or at prompt). */
        if (vm->phase == 1 && needs_preconditions(vm->info.flags) && !vm->req_done &&
            now >= vm->next_pre_check && !diag_busy(vm->dc)) {
            uint8_t q[3] = {0x01, 0x0D, 0x0C};
            if (diag_request_func(vm->dc, false, q, 3) == CA_OK) {
                vm->waiting_diag = true;
                vm->pre_recheck = true;
                return CA_MIN(vm->deadline, now + 1000);
            }
        }
        if (vm->waiting_input) {
            uint64_t next = vm->deadline;
            if (needs_preconditions(vm->info.flags) && vm->next_pre_check) next = CA_MIN(next, vm->next_pre_check);
            return next;
        }
        if (vm->rp) {
            uint64_t t = replay_poll(vm, now);
            if (vm->rp) return t;
        }
        if (vm->waiting_time) {
            if (now < vm->wake_at) {
                uint64_t next = vm->wake_at;
                if (needs_preconditions(vm->info.flags) && vm->next_pre_check) next = CA_MIN(next, vm->next_pre_check);
                return next;
            }
            vm->waiting_time = false;
        }
        if (vm->phase == 0) {
            preconditions(vm, now);
            continue;
        }
        if (vm->steps_executed > MAX_TOTAL_STEPS) {
            begin_cleanup(vm, RTN_RES_FAILED, "step limit exceeded");
            break;
        }
        if (vm->req_done) {
            vm->req_done = false;
            exec_req_result(vm);
            continue;
        }
        step(vm, now);
    }
    return rtn_vm_active(vm) ? now + 1000 : UINT64_MAX;
}
