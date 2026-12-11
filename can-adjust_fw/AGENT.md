# AGENT.md — can-adjust AI assistant context

Read this before changing anything. It describes the system, the source of
truth for hardware facts, conventions, and what is sensitive.

---

## What this project is

**can-adjust** is an OBD-II man-in-the-middle device: a small PCB between a
vehicle's OBD-II port (CAN1) and a scan tool (CAN2), with an ESP32-S3 bridging
the two buses in software. It can:

- **pass through** (bridge everything, log everything),
- **filter** (pass/block rules, ISO-TP aware; no in-flight rewriting),
- **learn** a scan tool's procedure (brake bleed, EPB service, resets…) as a routine,
- act as a **standalone scanner** (VIN, readiness, per-module DTCs, live PIDs, clear),
- **replay** learned routines with smart replay (request/response matching,
  tester-present, NRC 0x78, polling loops, prompts) without the scan tool.

Apps (Expo Exact, phase 2) connect over **BLE** (pairing, fallback), **Wi-Fi
WebSocket** (preferred when configured), or **USB serial** (development).

Plan and status: `docs/IMPLEMENTATION_PLAN.md`.

---

## Repository layout

```
can-adjust/
├── can-adjust/            KiCad project (schematic, PCB). can-adjust.net is the SOURCE OF TRUTH for hardware facts.
├── can-adjust_fw/         firmware (this file lives here)
│   ├── components/ca_core/   portable C11 core: driver, emulator, sim, engine, ISO-TP, diag, routines, protocol, crypto
│   ├── components/ca_esp/    ESP32-S3 platform: SPI/INT HAL, NimBLE, Wi-Fi+WebSocket+mDNS, USB serial, NVS, LittleFS, OTA
│   ├── components/nanopb/    vendored nanopb 0.4.9.1 runtime
│   ├── main/                 app_main + Kconfig (variants, pin map)
│   ├── host/                 native build: can-adjust-sim, tests, fuzzers
│   ├── proto/                canadjust.proto (+ nanopb .options)  — shared with the apps
│   ├── test/host|fuzz|target|fixtures
│   ├── tools/                gen_proto.sh, ca_client.py (BLE/serial/WS), sign_firmware.py, check_size.py
│   ├── keys/                 OTA public key (+ intentionally public DEV private key)
│   └── docs/                 IMPLEMENTATION_PLAN, PROTOCOL, ROUTINES, EMULATOR, TESTING
├── can-adjust_app/        bun workspace; packages/core = @canadjust/core (framework-free TS)
├── catalog/               community routine catalog (.cadj packages + index.json)
└── .github/workflows/     firmware, app-core, catalog, fw-release
```

---

## Hardware (from `can-adjust/can-adjust.net`)

| Function | Part / pin |
|---|---|
| MCU | **ESP32-S3FH4R2** bare QFN-56 (4 MB in-package flash, 2 MB quad PSRAM) |
| CAN controllers | 2 × **MCP2518FD** on shared SPI2: SCK 12, MOSI 11, MISO 13 |
| CAN1 (vehicle) | U2, CS **GPIO10**, INT1/RX **GPIO17**, INT0/TX **GPIO8** |
| CAN2 (scan tool) | U3, CS **GPIO9**, INT1/RX **GPIO14**, INT0/TX **GPIO7** |
| Transceivers | **TD501MCANFD** isolated CAN FD (U4, U5) + **MS4553S** per channel |
| Power | SY8303 buck, TLV75733 LDO |
| Crystals | 40 MHz (ESP32-S3 and each MCP2518FD) |
| Buttons | BOOT = GPIO0 (pairing: hold 3 s), EN |
| CAN2 termination | Switchable 120 Ω on **GPIO3** (`CONFIG_CA_PIN_CAN2_TERM`, default ON at boot, toggle via `ca_hal_set_can2_term` / console `term` / protocol) |
| Spare | GPIO4–6 (GPIO3–6 on `can-adjust.net` test points; GPIO3 designated for CAN2 termination per H1), I2C (SDA 1 / SCL 2), UART0 |

There are **no LEDs**: all status goes to the USB serial console and to the apps.
The MCP2518FD main `INT` pin is not wired; INT0/INT1 are configured as TX/RX
interrupt outputs (`IOCON.PM0 = PM1 = 0`).

### Reserved GPIOs by target

| Target | Flash / PSRAM | Reserved GPIOs | Notes |
|---|---|---|---|
| **PCB (`ESP32-S3FH4R2`)** | 4 MB in-package flash + 2 MB **quad** PSRAM | **GPIO26–32** (SPI0/1 flash & quad PSRAM) | **GPIO33–37 are NOT reserved** for quad PSRAM (unlike octal-PSRAM modules). GPIO3–6 are brought out as spare test points, with **GPIO3** designated for switchable CAN2 termination (H1). |
| **Devkit (`ESP32-S3-WROOM-1 N8R8`)** | 8 MB flash + 8 MB **octal** PSRAM | **GPIO26–32** (SPI flash/PSRAM) **and GPIO33–37** (octal PSRAM `SPIIO4–7` / `SPIDQS`) | Runs the `devkit-sim` variant (emulated controllers, simulated vehicle + tool). |

> Rationale: Avoid the stale generic "don't use GPIO 35–42" rule. On ESP32-S3,
> SPI0/1 occupies GPIO26–32 on all variants, and octal PSRAM additionally
> occupies GPIO33–37 on N8R8/N16R8 modules only — not on the quad-PSRAM
> `ESP32-S3FH4R2` used on the production PCB.

---

## Firmware architecture

```
engine task (core 1) ── engine_poll(): port service (SPI) → bridge/rules → idstats → rings
                                         diag client (ISO-TP) · module scan · PID poll · routine VM · auto-baud
service task (core 0) ── svc_poll(): engine events → responses/events, frame batches, id stats, logs, status
transports (core 0)  ── NimBLE GATT · esp_http_server WebSocket · USB-Serial-JTAG (COBS)  → svc_on_record()
sim task (core 0)    ── sim_world_advance(): vbus + MCP2518FD emulators + simulated vehicle/tool (sim variants)
```

- `ca_core` is **portable C11**; it builds unchanged for ESP-IDF and for the host
  (`host/CMakeLists.txt`). Everything testable lives there.
- Platform hooks: `ca_platform_now_us/log`, `ca_big_alloc` (PSRAM), mutexes,
  `ca_random`, and `ca_platform_t` (kv, Wi-Fi, OTA, storage, reboot).
- Engine ↔ service: frames via lock-free SPSC rings, everything else via the
  engine event queue; service → engine calls take the engine lock (short).
- Modes: `IDLE` (both listen-only), `PASS_THROUGH`, `LEARN`, `SCANNER` (device is
  the tester; tool side listen-only), `ROUTINE`. IDLE → PASS_THROUGH
  automatically when the scan tool talks (`auto_pass`). Diagnostics refuse to
  run while a scan tool is active in pass-through.

### Canonical frame

```c
typedef struct { uint64_t ts_us; uint32_t id; uint8_t bus, flags, len, rsv; uint8_t data[64]; } ca_frame_t;
/* bus: 0 vehicle (CAN1), 1 tool (CAN2); flags CA_F_EXT|RTR|FDF|BRS|ESI|TX|BLOCKED; len = bytes (0..64) */
```

Messages longer than a frame go through ISO-TP (`isotp.c`: classic + FD, escape
lengths up to 4 GiB, default buffers 4095 B for diagnostics, 64 KB in tests).

### Protocol + security

`proto/canadjust.proto`, one protocol over BLE/WS/serial. Pairing: X25519 →
HKDF → long-term key; every connection: HMAC challenge-response → AES-128-GCM
sealed records with replay counters. Pairing window: first boot until the first
client pairs, BOOT held 3 s, or an authenticated `OpenPairing`. Details:
`docs/PROTOCOL.md`. NVS is encrypted (HMAC eFuse scheme; Wi-Fi credentials and
client keys live there).

### Routines

RTN1 bytecode images (`include/ca/rtn.h`, `docs/ROUTINES.md`), stored on
LittleFS at `/lfs/veh/<VIN>/<uuid>.rtn`. The compiler is TypeScript
(`@canadjust/core/routine.ts`); C tests run TS-compiled fixtures. Any request
with SID 0x27 stops the VM with `RTN_RES_SECURITY` — never try to "replay" a key.

---

## Conventions

- **C11 only** in firmware. No C++. Errors are `ca_err_t` (negative), never `abort()`.
- Logging: `CA_LOGx(TAG, ...)`; never `printf` in `ca_core`.
- No blocking in the engine context; no SPI from the service context.
- Large buffers via `ca_big_alloc` (PSRAM on device).
- Every new behaviour in `ca_core` gets a host test (`test/host/test_*.c`, Unity,
  deterministic virtual clock). Protocol changes: update the `.proto`, run
  `tools/gen_proto.sh`, `bun run gen` in `can-adjust_app`, and the Python stub
  generation (see `.github/workflows/firmware.yml`).
- ESP-IDF pinned to **v5.5.6**.
- Build variants: `pcb`, `devkit-sim`, `pcb-sim` (`sdkconfig.defaults.<variant>`).

---

## What NOT to do

- Don't bridge CAN1/CAN2 in hardware or cross the isolation barrier with copper.
- Don't add termination on CAN1 (vehicle side is terminated by the car).
- Don't use **GPIO26–32** on any target (in-package SPI0/1 flash + quad PSRAM on `ESP32-S3FH4R2`; SPI flash on devkit), and don't use **GPIO33–37** on the `ESP32-S3-WROOM-1 N8R8` devkit (octal PSRAM). On the `ESP32-S3FH4R2` PCB, GPIO33–37 are not reserved for PSRAM.
- Don't change `partitions.csv` offsets without a migration plan (OTA devices in the field).
- Don't weaken: OTA signature verification, record sealing, replay counters, the pairing window, the 0x27 stop.
- Don't commit production signing keys. `keys/dev_ota_private.pem` is deliberately public and dev-only.
- Don't write project files outside `can-adjust/`, `can-adjust_fw/`, `can-adjust_app/`, `catalog/`, `.github/`.

---

## Design decisions log

| Decision | Rationale | Date |
|---|---|---|
| Netlist is the source of truth for hardware facts | docs had drifted (ISO1042/TCAN1051/WROOM) from the schematic | 2026-12 |
| Register-level MCP2518FD emulator behind the SPI HAL | the real driver is tested before the PCB exists; same code paths on device | 2026-12 |
| One portable core + host simulator executable | apps and CI talk to the full firmware without hardware | 2026-12 |
| Application-layer security on all transports | identical guarantees over BLE, Wi-Fi and USB; no TLS certificates on a LAN | 2026-12 |
| Routines as validated bytecode (RTN1), compiled in TypeScript | smart replay with loops/prompts; small, safe device VM; editable in the app | 2026-12 |
| LittleFS for routines (not NVS) | variable-size images, per-vehicle directories | 2026-12 |
| Expo Exact apps; BLE via per-platform native modules | Exact has no BLE package (Swift/Kotlin/Rust modules) | 2026-12 |
