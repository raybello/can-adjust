# Routines: learning, RTN1 format, replay

## Pipeline

```
LEARN mode (pass-through + capture)            @canadjust/core routine.ts                 device
 scan tool ⇄ device ⇄ vehicle  ──frames──▶ reassemble() ─▶ exchanges() ─▶ analyze() ─▶ Steps ─▶ compile() ─▶ RTN1 ─▶ /lfs/veh/<VIN>/<uuid>.rtn ─▶ VM
                                           (ISO-TP)        (req ⇄ rsp)    (editable)            (bytecode)
```

`analyze()` turns a transcript into editable steps:

| Observed | Step |
|---|---|
| `10 02/03` to a module | `cleanup` (module returns to default session on any exit) + the request |
| `3E` tester present | `tp_start` (median interval) after the session change, `tp_stop` before `10 01` |
| identical requests repeated until the answer changes | `poll` (interval = median gap, `until` = final response, `max` attempts) |
| gap > 2.5 s between exchanges | `prompt` ("Continue" / "Cancel") — the technician did something |
| 50 ms – 2.5 s gaps | `wait` (pacing like the original tool) |
| NRC 0x78 | absorbed (timeout extended to P2*) |
| negative response in the transcript | `allowNrc` on that step |
| `27` SecurityAccess | `security_gate` + flag `SECURITY_ACCESS` |
| `04 11 14 2E 2F 31 28 85` | flag `MODIFIES_VEHICLE` (+ `REQUIRE_STATIONARY` by default) |

Bridged echoes (`F_TX`) are ignored so each message is seen once.

## RTN1 image

Little-endian. Header 64 bytes:

| Off | Field |
|---|---|
| 0 | `"RTN1"` |
| 4 | u16 version = 1 · u16 header size = 64 |
| 8 | u32 flags: 1 SECURITY_ACCESS, 2 MODIFIES_VEHICLE, 4 REQUIRE_STATIONARY, 8 REQUIRE_ENGINE_OFF, 16 REQUIRE_ENGINE_ON |
| 12 | uuid[16] |
| 28 | u8 system (ECU TCM ABS BCM TPMS HVAC PDU BODY OTHER) · u8 bus · u16 max runtime s |
| 32 | u32 code_off · code_len · pool_off · pool_len |
| 48 | u16 name_ref · u16 vin_ref (pattern, `*`/`?` wildcards, 0xFFFF any) · u16 n_vars |
| 60 | u32 CRC-32 (IEEE) of the whole image with this field zero |

Pool: blobs `u16 len · bytes`, referenced by offset. Code: `u8 op · u8 operand_len · operands`;
jump targets are code offsets (an offset equal to `code_len` means "finish").

| Op | Operands |
|---|---|
| 01 SEND_RAW | u32 id · u8 flags(ext/fd/brs) · u16 data_ref |
| 02 REQ | u32 tx · u32 rx · u8 flags(EXT 1, FUNCTIONAL 2, TEMPLATE 4, ALLOW_NRC 8, ANY 16) · u16 payload_ref · u16 expect_ref (pattern = bytes · mask) · u16 timeout_ms · u16 fail_target · u16 pad |
| 03 WAIT | u32 ms |
| 04 TP_START / 05 TP_STOP | u32 id · u8 flags(ext 1, suppress 2) · u16 interval_ms / — |
| 06 PROMPT | u16 text_ref · u8 var · u8 n · u16 choice_ref[n≤4] |
| 07 CAPTURE | u8 var · u16 offset · u8 len (from the last response) |
| 08 JUMP / 09 JUMP_IF | u16 target / u8 var · u8 cmp(eq ne lt gt) · u32 value · u16 target |
| 0A SET / 0B ADD | u8 var · u32 value / delta |
| 0C PROGRESS | u8 pct · u16 text_ref |
| 0D RESULT | u8 status (0 ok, 1 fail) · u16 text_ref |
| 0E EXPECT | u16 pattern_ref · u16 target_if_no_match |
| 0F REPLAY | u16 blob_ref: records `u32 dt_us · u32 id · u8 flags · u8 len · data` (timing-faithful raw replay) |
| 10 CLEANUP | u32 tx · u32 rx · u8 ext |
| 11 SECURITY_GATE | u16 text_ref |

Templates (`REQ` flag 4): segments `0 · n · bytes` (literal) or `1 · var · off · len` (variable bytes).

`rtn_validate()` checks the CRC, every instruction length, every pool reference
and every jump target before anything runs (fuzzed in CI).

## VM guarantees

- Preconditions first (stationary: PID 0x0D = 0; engine off/on: PID 0x0C).
- VIN pattern must match the last VIN read (unless the user overrides).
- Any request whose first byte is **0x27** stops with `RTN_RES_SECURITY` and a
  readable explanation: the seed changes every time, so a recorded key cannot work.
- On every exit (done, failure, abort, timeout, step limit): tester present
  stops and every registered module receives `10 01`.
- Watchdog: header max runtime (default 600 s) and a step limit.
- Prompts suspend the VM until the app answers (`routine_input`).

## Packages and catalog

`.cadj` = manifest + RTN1 + editable steps (+ optional transcript), signed with
the author's Ed25519 key. See `can-adjust_app/packages/core/src/package.ts` and
`../../catalog/README.md`.
