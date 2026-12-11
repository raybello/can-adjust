# can-adjust

**can-adjust** is an open-source OBD-II **man-in-the-middle** for CAN and CAN FD.
A small board sits between a vehicle's OBD-II port and a diagnostic scan tool.
It bridges the two buses in software, so it can:

- **watch** everything both sides say (pass-through with full logging),
- **filter** what reaches the car (pass/block rules, ISO-TP aware),
- **learn** a scan tool's procedures (brake bleed, parking-brake service mode, resets, …),
- **replay** those procedures on its own, without the scan tool, and
- act as a **standalone scanner** (VIN, readiness, per-module trouble codes, live data, clear codes).

It is controlled from phone and desktop apps over **Bluetooth LE** or **Wi-Fi**,
and updates itself over the air with signed firmware.

```
 ┌─────────────┐   CAN1    ┌────────────────────────────────────┐   CAN2    ┌────────────┐
 │  Vehicle    │◀────────▶ │ can-adjust                          │◀────────▶ │ Scan tool  │
 │  OBD-II port│           │ ESP32-S3 + 2× MCP2518FD (CAN FD)    │           │ (optional) │
 └─────────────┘           │ isolated transceivers               │           └────────────┘
                           └──────────────┬─────────────────────┘
                                          │ BLE · Wi-Fi WebSocket · USB serial
                           ┌──────────────┴─────────────────────┐
                           │ Apps: iOS · Android · macOS ·        │
                           │ Windows · Linux (Expo Exact)         │
                           └────────────────────────────────────┘
```

> **Status (December 2026):** Phase 1 (firmware) is complete and validated on an
> ESP32-S3 dev board running the built-in simulator. Phase 2 (apps) is implemented
> with Expo Exact: every screen runs on the web and against the dev board over
> Wi-Fi; native Apple runs are in progress (see the plan's status table).
> Phase 3 is validation on the production PCB and real vehicles.
> See [`can-adjust_fw/docs/IMPLEMENTATION_PLAN.md`](can-adjust_fw/docs/IMPLEMENTATION_PLAN.md).

---

## Contents

- [What it does](#what-it-does)
- [Repository layout](#repository-layout)
- [Hardware](#hardware)
- [Try it without hardware](#try-it-without-hardware)
- [Firmware: build, flash, pair](#firmware-build-flash-pair)
- [Connecting: Bluetooth, Wi-Fi, USB](#connecting-bluetooth-wi-fi-usb)
- [Learning and replaying routines](#learning-and-replaying-routines)
- [The routine catalog](#the-routine-catalog)
- [Firmware updates (OTA) and releases](#firmware-updates-ota-and-releases)
- [Security model](#security-model)
- [Testing](#testing)
- [Continuous integration](#continuous-integration)
- [Roadmap](#roadmap)
- [Safety and legal](#safety-and-legal)
- [License](#license)

---

## What it does

| Capability | Details |
|---|---|
| **Pass-through** | Bridges CAN1 ↔ CAN2, classic CAN and CAN FD, 11- and 29-bit IDs. Auto-detects nominal and data bit rates. Bridge processing p99 < 1 ms (simulator). Every frame is time-stamped by the CAN controller. |
| **Rules (MITM)** | Pass or block by direction, ID/mask and payload byte. Offsets can be ISO-TP aware (byte 0 = the diagnostic service ID), and blocking a multi-frame message also blocks its continuation and flow-control frames. Example preset: "read-only scanner" blocks writes, resets, routines and code clearing. |
| **Scanner** | OBD-II (SAE J1979) modes 01/02/03/04/07/09/0A, UDS (ISO 14229) DTCs per module, VIN, readiness monitors, live PID polling, module discovery on 11- and 29-bit addressing, raw requests. |
| **Learn** | While a scan tool performs a procedure, the device records the diagnostic conversation. The app turns it into editable steps: requests and expected replies, tester-present keep-alive, polling loops, user prompts and pacing. |
| **Replay** | Routines compile to a small validated bytecode (RTN1) that the device runs. It handles response-pending, polls until a module reports completion, asks the user to act, and always returns modules to their default session on exit. Steps needing **SecurityAccess (0x27)** stop with an explanation, because the module's seed changes on every attempt. |
| **Live data for apps** | Raw frame stream, per-ID statistics for a heat map (rate, last payload, changed bytes), decoded signals, device status at 1 Hz. |
| **Connectivity** | Pairing over BLE. Configured Wi-Fi networks are preferred, with fallback to BLE. USB serial for development. All three carry the same encrypted protocol. |
| **Updates** | Signed OTA images from GitHub Releases, pushed by the app (BLE / Wi-Fi / USB) or pulled by the device over Wi-Fi. The bootloader rolls back if a new image fails its self-test. |

---

## Repository layout

```
can-adjust/
├── can-adjust/            KiCad project (schematic + PCB). can-adjust.net is the source of truth for hardware facts.
├── can-adjust_fw/         Firmware (ESP-IDF v5.5.6) and host tooling
│   ├── components/ca_core/   portable C11 core: MCP2518FD driver + emulator, simulator, engine, ISO-TP,
│   │                         diagnostics, routine VM, protocol, crypto. Builds for ESP32-S3 and natively.
│   ├── components/ca_esp/    ESP32-S3 platform: SPI/IRQ, NimBLE, Wi-Fi + WebSocket + mDNS, USB serial,
│   │                         encrypted NVS, LittleFS, OTA
│   ├── main/                 app entry point, Kconfig (variants, pin map)
│   ├── host/                 native build: can-adjust-sim, unit/integration tests, fuzzers
│   ├── proto/                canadjust.proto (device ↔ app protocol)
│   ├── test/                 host tests, fuzz targets, on-target tests, fixtures
│   ├── tools/                ca_client.py (BLE/serial/Wi-Fi CLI), sign_firmware.py, generators
│   ├── keys/                 OTA public key + an intentionally public DEV signing key
│   └── docs/                 plan, protocol, routines, emulator, testing
├── can-adjust_app/        Bun workspace for the apps
│   ├── app/                  the Expo Exact app (Contract UI + TypeScript data module, BLE modules)
│   ├── packages/core/        @canadjust/core: framework-free TypeScript client, crypto, transports,
│   │                         live model, drawing, decoders, routine analyzer/compiler, packages, CLI
│   ├── native/ble-desktop/   BLE for Linux/Windows (btleplug), not yet attached
│   └── assets/dtc.json       DTC descriptions (3,745 codes)
├── catalog/               Community routine catalog: signed .cadj packages + generated index.json
└── .github/workflows/     firmware, app-core, catalog, firmware release
```

Deeper documentation:

| Document | Contents |
|---|---|
| [`can-adjust_fw/README.md`](can-adjust_fw/README.md) | Firmware quick start, console commands |
| [`can-adjust_fw/AGENT.md`](can-adjust_fw/AGENT.md) | Architecture, conventions, what not to do (also read by AI assistants) |
| [`can-adjust_fw/docs/IMPLEMENTATION_PLAN.md`](can-adjust_fw/docs/IMPLEMENTATION_PLAN.md) | Specification, phases, status |
| [`can-adjust_fw/docs/PROTOCOL.md`](can-adjust_fw/docs/PROTOCOL.md) | Records, transports, pairing, every request and event |
| [`can-adjust_fw/docs/ROUTINES.md`](can-adjust_fw/docs/ROUTINES.md) | Learning pipeline, RTN1 format, VM guarantees |
| [`can-adjust_fw/docs/EMULATOR.md`](can-adjust_fw/docs/EMULATOR.md) | MCP2518FD emulator, virtual bus, simulated vehicle and tool |
| [`can-adjust_fw/docs/TESTING.md`](can-adjust_fw/docs/TESTING.md) | Every test layer and how to run it |
| [`catalog/README.md`](catalog/README.md) | Contributing routines |

---

## Hardware

| Block | Part | Notes |
|---|---|---|
| MCU | ESP32-S3FH4R2 | dual-core 240 MHz, 4 MB in-package flash, 2 MB quad PSRAM, BLE 5 + Wi-Fi |
| CAN controllers | 2 × MCP2518FD | CAN FD, shared SPI (SCK 12, MOSI 11, MISO 13); CS 10 / 9; RX interrupts 17 / 14 |
| Transceivers | TD501MCANFD (isolated) + MS4553S | galvanic isolation between each bus and the MCU |
| Power | SY8303 buck, TLV75733 LDO | from the vehicle's 12 V |
| User I/O | BOOT button (pairing), EN | no LEDs; status goes to the apps and the USB console |
| Spare GPIOs | GPIO3–6, I2C (SDA 1 / SCL 2), UART0 | GPIO3 is designated for switchable CAN2 120 Ω termination (H1) |

CAN1 (vehicle side) is not terminated, because the car already is. CAN2 (scan-tool side) is
a point-to-point link and gets switchable 120 Ω termination on **GPIO3** (default ON at boot;
`CONFIG_CA_PIN_CAN2_TERM`, configurable at runtime via `term [on|off|status]` or the app).

**Reserved GPIOs by target** (supersedes the stale generic "GPIO 35–42" rule):

| Target | PSRAM mode | Reserved GPIOs |
|---|---|---|
| **PCB (`ESP32-S3FH4R2`)** | 2 MB **quad** PSRAM (in-package) | **GPIO26–32** (SPI0/1 flash & quad PSRAM). **GPIO33–37 are NOT reserved** for quad PSRAM. |
| **Devkit (`ESP32-S3-WROOM-1 N8R8`)** | 8 MB **octal** PSRAM | **GPIO26–32** (SPI flash/PSRAM) **and GPIO33–37** (octal PSRAM). |

**Development board:** any ESP32-S3 with PSRAM runs the `devkit-sim` firmware,
which replaces the CAN hardware with the emulator and simulated vehicle. It has
been validated on a Freenove ESP32-S3-WROOM (N8R8).

---

## Try it without hardware

The whole firmware core runs natively with two emulated MCP2518FD controllers, a
simulated vehicle and a simulated scan tool.

Requirements: CMake ≥ 3.16, Ninja, a C compiler, Python 3, [Bun](https://bun.sh) 1.4.

```bash
cd can-adjust_fw
cmake -S host -B build-host -G Ninja && cmake --build build-host
ctest --test-dir build-host                       # 93 tests
./build-host/can-adjust-sim --scenario tool_idle  # serves ws://localhost:8730/v1; type 'help'
```

In another terminal, talk to it with the Python CLI:

```bash
cd can-adjust_fw
python3 -m venv tools/.venv && tools/.venv/bin/pip install -r tools/requirements-client.txt
tools/.venv/bin/python tools/ca_client.py pair --connected   # first client pairs freely
tools/.venv/bin/python tools/ca_client.py vin
tools/.venv/bin/python tools/ca_client.py dtc
tools/.venv/bin/python tools/ca_client.py monitor 10
```

…or with the TypeScript CLI:

```bash
cd can-adjust_app && bun install
bun packages/core/src/cli.ts pair
bun packages/core/src/cli.ts learn brake_bleed /tmp/bleed.json        # record the simulated tool
bun packages/core/src/cli.ts compile /tmp/bleed.json "Brake bleed" ABS /tmp/bleed.rtn
bun packages/core/src/cli.ts sim idle                                 # unplug the tool, fresh car
bun packages/core/src/cli.ts push 1HGCM82633ASIM001 /tmp/bleed.rtn
bun packages/core/src/cli.ts run 1HGCM82633ASIM001 /tmp/bleed.rtn     # replays without the tool
```

Simulator scenarios: `idle`, `drive_cycle`, `abs_fault`, `tool_read_dtcs`,
`tool_clear_dtcs`, `tool_brake_bleed`, `tool_epb_service`, `tool_oil_reset`,
`tool_idle`, `fd_vehicle`, `ext29`, `baud250`, `bus_errors`, `silent`.

---

## Firmware: build, flash, pair

Install [ESP-IDF v5.5.6](https://docs.espressif.com/projects/esp-idf/en/v5.5.6/esp32s3/get-started/), then:

```bash
. ~/esp/esp-idf-v5.5.6/export.sh
cd can-adjust_fw

# development board (simulator inside)
idf.py -B build-devkit -D SDKCONFIG=build-devkit/sdkconfig \
       -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.devkit-sim" build
idf.py -B build-devkit -p /dev/cu.usbmodemXXXX flash monitor

# can-adjust PCB
idf.py -B build-pcb -D SDKCONFIG=build-pcb/sdkconfig \
       -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.pcb" build
```

| Variant | CAN | Use |
|---|---|---|
| `pcb` | real MCP2518FDs | the product |
| `devkit-sim` | emulator + simulated vehicle/tool | development on any ESP32-S3 dev kit |
| `pcb-sim` | emulator on the PCB | app development on the real board |

> **First boot burns one eFuse key block** (BLOCK_KEY5). The key it holds encrypts
> the NVS partition, where the Wi-Fi credentials and pairing keys live. This is
> irreversible but affects nothing else.

**Pairing:** a new device accepts pairing until its first client pairs.
Afterwards, hold **BOOT for 3 s** (or type `pair` on the USB console) to open a
120-second pairing window. At pairing time you choose the connectivity profile:

- **Connected:** Wi-Fi allowed; OTA by app push or device pull.
- **Bluetooth-only:** the Wi-Fi radio never starts; OTA is pushed over BLE by the app.

USB console commands: `help status mode term pair clients log scenario scenarios tool fault reboot factory-reset`.

---

## Connecting: Bluetooth, Wi-Fi, USB

All three transports carry the same encrypted protocol ([`docs/PROTOCOL.md`](can-adjust_fw/docs/PROTOCOL.md)).

```bash
cd can-adjust_fw
C=tools/.venv/bin/python
$C tools/ca_client.py scan                                         # find devices over BLE
$C tools/ca_client.py --ble <address> pair --connected
$C tools/ca_client.py --ble <address> status
$C tools/ca_client.py --serial /dev/cu.usbmodemXXXX status
$C tools/ca_client.py --ws ws://ca-xxxxxx.local:8730/v1 monitor 10
```

**Wi-Fi setup** without typing secrets on the command line: put them in a
git-ignored `.env` at the repository root

```
CA_WIFI_SSID=MyNetwork
CA_WIFI_PASSWORD=MyPassword
```

and run `$C tools/ca_client.py --ble <address> wifi-env`. The password travels
inside the encrypted session and is stored in encrypted NVS; the CLI never
prints it. The device joins the highest-priority configured network in range and
advertises itself over mDNS (`_canadjust._tcp`, `ca-xxxxxx.local`). If the network
disappears it keeps serving over BLE and retries with backoff (30 s → 10 min).

Measured on the dev board: BLE (MTU 247, 30 ms interval) streams the full
simulated bus (~1,400 frames/s) with no drops, and also carries the heat-map
statistics (~410 ID updates/s).

> On macOS, the app that runs these tools needs **Bluetooth** and
> **Local Network** permission (System Settings → Privacy & Security).
> BLE clients on Apple platforms must respect `canSendWriteWithoutResponse`:
> CoreBluetooth silently drops write-without-response packets otherwise.

---

## The apps

[`can-adjust_app/app`](can-adjust_app/app/README.md) is one Expo Exact source for
the web, macOS, iOS, Android, Linux and Windows: a dark developer-tool layout with a
section rail, a device selector and streaming switch, an inspector, a docked
developer log and a status bar (tabs and sheets on phones). Screens: Connect
(pairing, profile, Wi-Fi), Dashboard (widgets), Heat map + ID detail, Trace,
Graphs, Logging, Scanner, Functions, Learn, Rules, Device (firmware, bus, log,
simulator).

```bash
cd can-adjust_app/app && EXACT=~/Github/exact bun exact.mjs --help   # Exact checkout at EXACT_COMMIT
cd .. && bun install && cd app
tools/sim.sh &              # simulator with the pairing window kept open
bun exact.mjs web           # http://127.0.0.1:8765/ → Connect → Simulator on this computer → Pair
```

## Learning and replaying routines

1. Put the device in **Learn** mode and let the scan tool perform the procedure.
2. The analyzer (`@canadjust/core` `analyze()`) reassembles ISO-TP, pairs requests
   with replies, and produces steps: session changes and cleanup, tester present,
   polling loops, user prompts for long pauses, pacing waits, and SecurityAccess gates.
3. Review and edit the steps; `compile()` produces an RTN1 image.
4. Upload it for the vehicle (stored per VIN on the device) and run it, with or
   without the scan tool connected (the tool must be idle).

Before running, the device checks preconditions (for example vehicle stationary)
and the VIN pattern. It reports progress and prompts to the app, and always
returns touched modules to the default session, whether the routine succeeds,
fails or is aborted.

The full format and guarantees are in [`docs/ROUTINES.md`](can-adjust_fw/docs/ROUTINES.md).

---

## The routine catalog

[`catalog/`](catalog/) is a community collection of routines as signed `.cadj`
packages (manifest + RTN1 image + editable steps, Ed25519-signed by the author).
Anyone can contribute a routine by pull request. CI verifies every signature,
every image and the generated `index.json`, which the apps download. See
[`catalog/README.md`](catalog/README.md).

---

## Firmware updates (OTA) and releases

Pushing a tag `fw-vX.Y.Z` runs [`fw-release.yml`](.github/workflows/fw-release.yml). It:

1. builds `pcb`, `devkit-sim` and `pcb-sim` with ESP-IDF v5.5.6,
2. embeds the production public key derived from the `OTA_SIGNING_KEY` secret,
3. signs each image (ECDSA P-256 over SHA-256), and
4. publishes the images, `*.sig.json` and `manifest.json` on GitHub Releases.

Devices accept an image only if its SHA-256 matches and its signature verifies
against the compiled-in key. After rebooting, the new image must pass a
self-test (both CAN controllers up) or the bootloader rolls back.

```bash
# push an image (BLE, Wi-Fi or USB); chunks are pipelined
$C tools/ca_client.py --ble <address> ota can-adjust-devkit-sim.bin can-adjust-devkit-sim.bin.sig.json
# or let the device download it itself over Wi-Fi
$C tools/ca_client.py --ble <address> ota-pull \
   https://github.com/raybello/can-adjust/releases/download/fw-vX.Y.Z/manifest.json devkit-sim
```

Validated on the dev board: tampered images are rejected; push works over BLE
(pipelined, about 1.5–2 min for 1.4 MB with Wi-Fi up) and USB serial (about 50 s);
the device-side pull from GitHub Releases over Wi-Fi works (about 40 s and the
fastest path); self-test cancels rollback.

> Local builds embed the **dev** key (`can-adjust_fw/keys/`, intentionally public).
> A board flashed with a release accepts only production-signed updates, and vice
> versa; re-flash over USB to switch.

---

## Security model

- **Pairing:** X25519 key agreement → HKDF → a 32-byte long-term key per client.
  Allowed only while the pairing window is open (first boot, BOOT held 3 s, or
  opened by an already-authenticated client).
- **Every connection:** HMAC challenge-response, then AES-128-GCM sealed
  records with per-direction keys and replay counters. The same scheme runs on
  BLE, Wi-Fi and USB, so there are no TLS certificates to manage on a LAN.
- **At rest:** pairing keys and Wi-Fi credentials are stored in encrypted NVS
  (key derived from an eFuse HMAC key).
- **Firmware:** signed images, verified before activation, plus app rollback. Flash
  encryption and Secure Boot v2 are planned for production units (Phase 3).
- **Known trade-off:** pairing uses no PIN, so someone with physical access during
  an open pairing window could pair. The window is short and needs the button.

Implementations in C (mbedTLS), TypeScript (noble) and Python (cryptography)
are tested against RFC vectors and against each other.

---

## Testing

| Layer | Count | Command |
|---|---|---|
| C host tests: emulator, driver, ISO-TP, simulator, engine, crypto, protocol | 93 | `ctest --test-dir can-adjust_fw/build-host` |
| Fuzzing: RTN1 validator, ISO-TP receiver, unauthenticated records | 3 targets | Linux + clang, `-DCA_FUZZ=ON` |
| TypeScript unit + end-to-end against `can-adjust-sim` | 52 | `cd can-adjust_app/packages/core && bun test` |
| App contract tests (web) against `can-adjust-sim` | 5 | `cd can-adjust_app/app && tools/sim.sh & bun exact.mjs test web` |
| On-target (dev board: USB serial + BLE) | 5 | `CA_PORT=/dev/cu.usbmodemXXXX CA_BLE=1 tools/.venv/bin/pytest test/target` |

Highlights: the end-to-end suite learns a brake-bleed procedure from the
simulated scan tool through the bridge, compiles it, uploads it and replays it on
a fresh simulated car without the tool. The C engine also runs the
TypeScript-compiled routine (cross-language fixture). Details are in
[`docs/TESTING.md`](can-adjust_fw/docs/TESTING.md).

---

## Continuous integration

| Workflow | Runs |
|---|---|
| `firmware` | host tests with ASan + UBSan, 60 s per fuzz target, generated-code check, ESP-IDF builds of all variants with a 95 % image-size gate |
| `app-core` | builds the simulator, typechecks and runs the TypeScript unit and end-to-end tests; builds the Exact app at the pinned commit (Contract + TypeScript check) and runs its contract tests on the web host against the simulator |
| `catalog` | verifies every routine package and `index.json` |
| `firmware release` | on `fw-v*` tags: build, sign, publish to GitHub Releases |

---

## Roadmap

| Phase | Scope | State |
|---|---|---|
| 1 | Firmware, simulator, protocol, security, OTA, `@canadjust/core`, catalog | done |
| 2 | Apps with [Expo Exact](https://github.com/expo/exact): pairing, dashboard, CAN heat map, trace, graphs, logging/export, scanner, learn wizard, routine runner, MITM rules, OTA. BLE through native modules (Swift / Kotlin / Rust). | implemented; native platform runs in progress |
| 3 | Production PCB bring-up, real vehicles, 24 h soak, Secure Boot + flash encryption | planned |

---

## Safety and legal

Routines can change how vehicle systems behave (brakes, parking brake, airbags,
engine). Use them only if you understand the procedure, on a stationary vehicle,
following the manufacturer's service information. Catalog packages are
contributed by the community. "Verified" means signed by a maintainer key, not
"safe for your vehicle". You use this project at your own risk. Respect your
local laws and the terms of any software or vehicle you work with.

---

## License

MIT for software. Hardware design files are additionally released under
CERN-OHL-P v2. Third-party components keep their licenses: nanopb (zlib),
mbedTLS (Apache-2.0), Unity (MIT), noble (MIT), protobuf-es (Apache-2.0).
