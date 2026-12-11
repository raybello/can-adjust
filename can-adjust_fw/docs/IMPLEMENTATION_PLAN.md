# can-adjust — Implementation Plan & Technical Specification

> ## Status — 2026-12-07: Phase 2 (apps) implemented on web; native Apple runs pending
>
> Exact pinned at `7fda4e5a750ffbb2923437c8bae5670cbfdffac2` (`can-adjust_app/app/EXACT_COMMIT`); Xcode 27.2.
>
> | Milestone | State | Evidence |
> |---|---|---|
> | 2.0 spike (go/no-go) | **go** | WS to the sim through `@canadjust/core` in an Exact data module; full sim bus (~1.4k frames/s) + synthetic 2.4k frames/s through AES-GCM + decode + model: ~3.75k frames/s, pump < 1 ms/tick, 0 drops (web). Canvas heat map with 300–400 IDs drawn from module state in < 1 ms/frame. CoreBluetooth module compiles and links into the macOS app. Exact constraints and how they were met: no ambient timers/callbacks in data modules → `QueuedTransport` + `pump()` inside the 10 Hz `liveState` answer, `DeviceClient.tick()` deadlines; randomness only at an answer's start → pairing/auth draw it up front |
> | 2.1 core: proto, crypto, transports, models | done | `link.ts` (queued transport for BLE/WS/serial framing), `live.ts` (frame ring, per-ID rate/jitter/bit flips/history, signal series, logs), `draw.ts`, `signals.ts` (DBC, manual), `services.ts` (UDS trace decode, rule presets, releases, vPIC, catalog, log export with gaps); 52 core tests; CI e2e against the sim |
> | 2.2 onboarding, pairing, profile, Wi-Fi, device settings | done | Connect screen (BLE scan, mDNS, address, simulator, USB), pair + profile choice, device-side Wi-Fi scan/add/forget; Device screen (identity, pairing window, clients/revoke, profile, reboot, factory reset) |
> | 2.3 heat map, trace, ID detail | done | Canvas heat map (recency = brightness, rate = hue, changed-byte pulses, bus filter, sort, search, tap → detail: rate/jitter/count, history, bit-flip view, signals, graph byte, define signal, block rule); virtualized trace with filters, pause, ISO-TP/UDS decoded view |
> | 2.4 signals, dashboard, graphs | done | OBD PIDs, DBC import, manual signals; dashboard widgets (gauge, number, sparkline, bar) bound to any signal; multi-signal plot with window, pause/follow, cursor readout |
> | 2.5 logging + exports | done | app-side sessions with name/vehicle/notes and filters, gaps marked; candump / CSV / Vector ASC / SavvyCAN export + share |
> | 2.6 scanner | done | VIN (+ NHTSA vPIC), readiness, module scan, per-module stored/pending/permanent DTCs with the bundled library (`can-adjust_app/assets/dtc.json`, 3,745 codes) + user definitions, freeze frame, clear with confirmation, live PIDs → dashboard |
> | 2.7 learn, routines, packages | done | record → analyze (27 steps from the sim's brake bleed) → edit → compile → upload; Functions by system (ECU…OTHER) with flags up front, run/prompt/abort, 0x27 explanation; `.cadj` sign/verify/import/export/share; catalog browse + install |
> | 2.8 MITM rules | done | presets (pass, read-only scanner, OBD-II only, isolate tool), custom rules, live hit counters (read-only preset verified blocking the sim tool's clear-codes) |
> | 2.9 OTA UI + release pipeline | done, verified on the dev board | releases listed from GitHub; `fw-v0.1.11` built and signed by CI (production key). From the app over Wi-Fi: **device pull** 0.1.10 (local) → 0.1.11 into the other slot, self-test kept it; **app push** of the 1.41 MB image in 69 s (~20 KB/s), signature verified, rebooted from `ota_0`. Push is paced from the 10 Hz pump: Exact admits at most 256 socket operations per answer, which a one-answer upload of ~800 chunks exceeded. In a browser GitHub downloads have no CORS, so the web build installs from picked `manifest.json` + `.bin` |
> | 2.10 platform rollout | partial | **web**: all screens, 6 contract tests in CI against the sim. **Real board over Wi-Fi from the app**: pair, stream 1.26k frames/s / 0 drops, VIN, DTCs. **macOS** (2026-12-07): launches and passes 6/6 contract tests on the native host, repeatedly. The earlier "XProtect blocks Exact apps" was a revoked signing certificate (`CSSMERR_TP_CERT_REVOKED`). Native hosts allow `socket.send` only in synchronous/in-flight contexts, so every request after an `await` (auth, setProfile, subscribe…) threw and pairing never finished; writes now fall back to a queue the pump flushes. **iOS** (2026-12-07): signed with a development profile and installed on an iPhone 13; used by hand against the sim. Fixed there: heat map drew all white (the native canvas ignored `hsl()` fill strings; colours are `rgb()` now), scrolling the heat map selected an ID (now selects on a lift within 10 pt), and Trace/Graphs/Logging/Learn/Rules had no way in on a phone ("More" lists them). Phone suite `app/tools/device.test.contract` written; its on-device run is blocked because Exact's XCTest touch runner cannot reach the Mac (iOS Local Network / UI Automation for ExactTouches-Runner). **Android**: Kotlin BLE module written, not built. **Linux/Windows**: btleplug BLE library + std-only shim written, not attached (Exact admits only prebuilt libraries in shims) — Wi-Fi/USB work |
>
> Found and fixed on the way: the firmware's WebSocket transport never answered on ESP-IDF 5.5 (the handshake callback is not delivered, so no link was attached; `wifi.c` now attaches on the first frame). Phase 1 had not exercised WS on hardware.

> ## Status — 2026-12-07: Phase 1 (firmware) implemented
>
> | Milestone | State | Evidence |
> |---|---|---|
> | 1.0 scaffold, variants, partitions, console, CI | done | `pcb`, `devkit-sim`, `pcb-sim` build with ESP-IDF v5.5.6 (pcb image 1.45 MB = 82 % of slot); `.github/workflows/firmware.yml` |
> | 1.1 common, HAL/OSAL, host build, Unity | done | `host/`, `test/host/` |
> | 1.2 MCP2518FD emulator + driver + bit timing | done | 19 tests (`test_mcp2518fd.c`), `docs/EMULATOR.md` |
> | 1.3 vbus, sim vehicle/tool, scenarios, auto-baud | done | 8 sim tests; auto-baud finds 500k, 250k, 500k/2M FD |
> | 1.4 bridge, modes, rules (ISO-TP aware), latency | done | p99 bridge processing < 1 ms in sim |
> | 1.5 ISO-TP, OBD-II, UDS, module discovery | done | 27 ISO-TP/parser tests; scanner tests incl. 29-bit and FD |
> | 1.6 protocol, security, transports, pairing, conn_mgr, encrypted Wi-Fi creds | done; on target: USB serial + BLE verified | Freenove N8R8 (2026-12-07): boots, NVS encrypted, 5/5 target tests pass (serial + BLE pair/auth, scanner, streaming, bridge + learn). Wi-Fi: joins from encrypted credentials, rejoins after reboot, mDNS advertised, Wi-Fi loss falls back to BLE without dropping the BLE link. WebSocket-over-Wi-Fi client check pending (macOS Local Network permission blocked the test host) |
> | 1.7 streams (frames, id stats, PID polling, drops) | done | BLE on target (MTU 247, 30 ms interval): full sim bus ~1.4k frames/s, 0 drops; id stats ~410 updates/s |
> | 1.8 learn, RTN1 + VM + storage, compiler (TS) | done | learn → compile → upload → replay of brake bleed in e2e; 0x27 gate; TS fixture runs in C |
> | 1.9 OTA push/pull, signing, rollback | done, verified on target | releases fw-v0.1.0..0.1.6 built + signed by CI (production key in `OTA_SIGNING_KEY`); on the board: tampered image rejected (BLE), push over BLE (pipelined, window 4: 87–135 s for 1.44 MB ≈ 10–16 KB/s while Wi-Fi is also up, 63–68 s without contention; was 2 min 39 s stop-and-wait) and USB serial (≈50 s, stop-and-wait: the USB-Serial-JTAG driver has no flow control), device-side pull from GitHub Releases over Wi-Fi (~41 s), self-test cancels rollback. Fixed on the way: Wi-Fi hooks bound after the platform copy, HTTP buffers too small for GitHub redirects, mbedTLS out of internal RAM (now PSRAM), full-image erase in ota_begin stalling BLE (now incremental), Wi-Fi reconnect scans starving BLE during uploads (deferred), console blocking 50 ms per log line when no USB host reads (now non-blocking). Client: macOS CoreBluetooth drops write-without-response when not ready (now paced) |
> | 1.10 hardening | partial | fuzz targets + CI job (not run locally: no libFuzzer on Apple clang); 24 h soak and stack audit **pending hardware** |
>
> Also delivered: `@canadjust/core` (TS client, crypto, transports, OBD decoders, analyzer/compiler, `.cadj` packages,
> catalog tooling, CLI), the community catalog at `/catalog` with two signed simulator routines, `tools/ca_client.py`
> (BLE/serial/WS), on-target pytest suite (`test/target/`).
>
> **Deviations from the plan below:** portable modules are one `ca_core` component (not one component per module);
> host tests use ASan+UBSan on Linux CI but UBSan only on macOS (ASan deadlocks at start-up on this macOS);
> MCP2518FD RAM plan reduced (FD: TEF 8, TXQ 6, RX 13) because the controller allocates all 31 FIFOs;
> the BLE INFO characteristic is plain text; link-layer BLE encryption is optional (security is application-layer).
>
> **Open items that need you / hardware:** flash `devkit-sim` and run `test/target` (USB + BLE), measure BLE throughput,
> 24 h soak, add the CAN2 termination to the schematic (firmware drives GPIO3 by default), push to GitHub so CI runs,
> create the `OTA_SIGNING_KEY` secret before the first `fw-v*` tag.


Status: draft v1 · 2026-12-06 · supersedes the firmware/app sections of `AGENT.md` and `README.md` where they conflict.

---

## 0. Decisions locked from Q&A

| # | Decision |
|---|---|
| 1 | **The KiCad netlist (`can-adjust/can-adjust.net`) is the source of truth.** AGENT.md/README get rewritten to match in M1.0. |
| 2 | MCU is **ESP32-S3FH4R2** (bare QFN-56, 4 MB in-package flash, 2 MB quad PSRAM). No external flash. |
| 3 | **CAN FD + auto-baud** on both buses (nominal and data phase). |
| 4 | No LEDs. All status goes over the USB serial console and over BLE/Wi-Fi. |
| 5 | Dev hardware until the PCB arrives: **ESP32-S3-WROOM-1 devkit**, no MCP2518FD → firmware ships a register-level **MCP2518FD emulator**. |
| 6 | MITM = **pass / block** rules only. No in-flight rewriting. The device originates frames only when it acts as a scanner or replays a routine. |
| 7 | Routines are **smart replay** (request/response aware, tester-present, NRC 0x78 handling, user prompts, loops). SecurityAccess (0x27) is detected and clearly flagged as not replayable. |
| 8 | Device is a **standalone scanner**: VIN, readiness, per-module DTCs, freeze frame, live data, clear DTCs. Advanced functions (brake bleed, EPB service, resets) are **learned, stored per vehicle on the device**, and shareable as packages. |
| 9 | Apps built with **Expo Exact** (`github.com/expo/exact`), from one source. |
| 10 | All platforms Exact supports (iOS, macOS, Android, Windows, Linux, web). Internet allowed. Connectivity profile (**Connected**: Wi-Fi + OTA, or **Bluetooth-only**) is chosen at first pairing. |
| 11 | DTC descriptions from the wzr1337 gist (~3,740 codes, JSON). Users can add manual definitions for codes the library doesn't have. |
| 12 | Logging is **app-side** always. |
| 13 | Pairing is always over BLE. Wi-Fi is optional. If the configured Wi-Fi is absent, the device falls back to BLE. |
| 14 | Simple BLE pairing. **Wi-Fi credentials encrypted** in transit and at rest. |
| 15 | OTA firmware updates: yes. |
| 16 | Phases: **1 firmware → 2 apps → 3 validation on real PCB**. |
| 17 | New `can-adjust_app/` folder. GitHub Actions runs all tests. |
| 18 | No real CAN captures yet → simulator ships synthetic vehicles and scan tools. Log replay is added when captures exist. |

---

## 1. Hardware as the firmware sees it (from netlist)

| Function | ESP32-S3 pin | Peripheral |
|---|---|---|
| SPI SCK / MOSI / MISO (shared) | GPIO12 / GPIO11 / GPIO13 | SPI2 (FSPI). These are the FSPI IO-MUX pins, so no GPIO-matrix delay. |
| CAN1 (vehicle) CS | GPIO10 | U2 MCP2518FD |
| CAN1 INT1 (RX) / INT0 (TX) | GPIO17 / GPIO8 | U2 GPIO1/INT1, GPIO0/INT0 |
| CAN2 (scan tool) CS | GPIO9 | U3 MCP2518FD |
| CAN2 INT1 (RX) / INT0 (TX) | GPIO14 / GPIO7 | U3 GPIO1/INT1, GPIO0/INT0 |
| CAN2 termination (H1) | GPIO3 | Switchable 120 Ω termination (`CONFIG_CA_PIN_CAN2_TERM`, default ON at boot) |
| Spare | GPIO4–6 (GPIO3–6 on netlist test points), I2C SDA=GPIO1 / SCL=GPIO2 | unused (reserved) |
| Reserved (flash/PSRAM) | PCB (`ESP32-S3FH4R2`, quad PSRAM): GPIO26–32; Devkit (`WROOM-1 N8R8`, octal PSRAM): GPIO26–32 & GPIO33–37 | GPIO33–37 are NOT reserved on quad-PSRAM FH4R2 |
| Console / flashing | USB D−/D+ (GPIO19/20), UART0 | USB-Serial-JTAG primary |
| Buttons | GPIO0 (BOOT, SW2), CHIP_PU (EN, SW1) | BOOT is reused at runtime as the **pairing button** |

Transceivers: TD501MCANFD isolated CAN FD (U4 for CAN1, U5 for CAN2), with an MS4553S on each channel. The main `INT` pin of each MCP2518FD is not wired. INT0/INT1 are configured through `IOCON` as TXIF/RXIF outputs.

**Hardware flags to resolve before PCB fab (affect firmware behavior):**
- **H1. No 120 Ω termination found** in the netlist. CAN2 (device ↔ scan tool) is a point-to-point bus, and scan tools are normally unterminated, so the device end almost certainly needs termination. Recommendation: switchable split termination on CAN2, driven by a spare GPIO (GPIO3–6). CAN1 stays unterminated, as already decided.
- **H2.** Check the TD501MCANFD max data rate and loop delay in its datasheet. These set the FD data-phase ceiling and the Transmitter Delay Compensation (TDC) values.
- **H3.** Devkit (WROOM-1) PSRAM is likely **octal** and the FH4R2 is **quad**, so there are separate sdkconfig fragments per board.

---

## 2. System architecture

```
 ┌──────────── can-adjust device (ESP32-S3) ────────────────────────────────┐
 │ core 1 (real-time)                     core 0 (connectivity)             │
 │  ┌─────────┐  ┌────────┐  ┌────────┐    ┌──────────┐ ┌───────────────┐  │
 │  │ can_io  │→ │ bridge │→ │ frame  │ →  │ streams  │→│ secure session│  │
 │  │ (SPI,   │  │ +rules │  │ fan-out│    │ batches, │ │ AES-GCM       │  │
 │  │ INT ISR)│← │        │  │ (rings)│    │ id stats │ └──────┬────────┘  │
 │  └────┬────┘  └───┬────┘  └───┬────┘    └──────────┘   ┌────┴─────────┐ │
 │       │           │       ┌───┴─────┐   ┌──────────┐   │ transports   │ │
 │  ┌────┴─────┐     │       │ isotp → │   │ dispatch │←→ │ BLE (NimBLE) │ │
 │  │mcp2518fd │     │       │ diag /  │←→ │ (proto)  │   │ WS (Wi-Fi)   │ │
 │  │ driver   │     │       │ routine │   └──────────┘   │ USB serial   │ │
 │  └────┬─────┘     │       │ VM/rec  │   conn_mgr · ota · storage(LFS)  │
 │  ┌────┴──────── HAL ───────────────┐                    console         │
 │  │ real SPI  |  MCP2518FD emulator ← vbus ← sim vehicle / sim tool │      │
 └──┴──────────────────────────────────────────────────────────────────────┘
          ▲ BLE / Wi-Fi WebSocket / USB serial (same protocol, same encryption)
 ┌────────┴──────── can-adjust_app (Expo Exact) ─────────────────────────────┐
 │ Contract UI  ←→  app.ts (data)  ←→  @canadjust/core (TS, framework-free)  │
 │ native module: Swift CoreBluetooth (iOS/macOS) · Kotlin (Android) ·       │
 │                Rust btleplug (Windows/Linux)                               │
 └────────────────────────────────────────────────────────────────────────────┘
```

Design rules:
- **One protocol, three transports.** BLE, WebSocket and serial carry the identical encrypted message stream. The app's logic doesn't know which one is active.
- **Portable core.** Every component above the HAL/OSAL is plain C11. It compiles for ESP-IDF and for macOS/Linux (the host build).
- **CAN path never waits on connectivity.** Stream consumers read from rings and drop on overflow, with drop counters. The bridge never blocks.
- **Determinism in sim.** The simulator runs on a virtual clock, so tests are reproducible from a seed.

---

## 3. Firmware (Phase 1) — specification

### 3.1 Toolchain & build variants
- ESP-IDF: pin the latest stable release at kickoff (≥ v5.4). C only. NimBLE host. LittleFS via `joltwallet/littlefs`. nanopb for protobuf.
- Three device builds plus one host build:

| Variant | Target | CAN backend | Purpose |
|---|---|---|---|
| `pcb` | ESP32-S3FH4R2 board | real SPI → MCP2518FD | product |
| `devkit-sim` | ESP32-S3-WROOM-1 | MCP2518FD **emulator** + virtual vehicle and tool | real BLE/Wi-Fi/OTA handshakes on real silicon, before the PCB exists |
| `pcb-sim` | PCB | emulator (CAN hardware ignored) | app testing on the product board |
| `host` | macOS/Linux process | emulator + vehicle/tool | app development with no hardware, CI end-to-end tests. Serves WebSocket on `localhost:8730` and advertises mDNS. |

Selected with `idf.py -DCA_VARIANT=… -DSDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.<variant>"`. The host build is a standalone CMake project in `host/`.

### 3.2 Partition table (4 MB)

| Name | Type | Offset | Size | Use |
|---|---|---|---|---|
| nvs | data/nvs | 0x9000 | 24 KB | config, bonds, **encrypted** Wi-Fi creds |
| otadata | data/ota | 0xF000 | 8 KB | |
| phy_init | data/phy | 0x11000 | 4 KB | |
| nvs_keys | data/nvs_keys | 0x12000 | 4 KB | NVS encryption keys (HMAC scheme) |
| ota_0 | app | 0x20000 | 1.6875 MB | |
| ota_1 | app | 0x1D0000 | 1.6875 MB | |
| storage | data/littlefs | 0x380000 | 512 KB | per-vehicle routines and catalogs |

Budget: image ≤ 1.6 MB (BLE + Wi-Fi + mbedTLS ≈ 1.2–1.4 MB). CI fails when the image exceeds 95 % of the slot. 512 KB of routine storage holds roughly 100–300 routines (typically 1–8 KB each). Raw learn transcripts live in the app, not on the device.

### 3.3 Task & memory layout

| Task | Core | Prio | Role |
|---|---|---|---|
| `can_io` | 1 | 22 | INT ISR → task notify. Drains RX FIFOs and TEF, services the TX queue, reads TBC timestamps. |
| `bridge` | 1 | 21 | rules, forwarding, fan-out to consumer rings |
| `diag` | 1 | 18 | ISO-TP channels, scanner engine, routine VM, learn recorder |
| `stats` | 0 | 10 | per-ID statistics, bus load, 20 Hz delta snapshots |
| `proto` | 0 | 12 | decode/dispatch requests, encode events |
| BLE host / Wi-Fi / httpd | 0 | IDF default | transports |
| `conn_mgr`, `ota`, `storage`, `console` | 0 | 5–9 | |

Large buffers (frame rings, ISO-TP reassembly pool, stats table) go in **PSRAM**. ISR-touched and SPI DMA buffers go in internal RAM.

### 3.4 Canonical frame type (replaces AGENT.md struct)

```c
typedef enum { CA_BUS_VEHICLE = 0, CA_BUS_TOOL = 1 } ca_bus_t;     // CAN1=U2, CAN2=U3
enum { CA_F_EXT = 1<<0, CA_F_RTR = 1<<1, CA_F_FDF = 1<<2, CA_F_BRS = 1<<3,
       CA_F_ESI = 1<<4, CA_F_TX = 1<<5 /* originated by device */, CA_F_BLOCKED = 1<<6 };

typedef struct {
    uint64_t ts_us;      // device monotonic µs (MCP2518FD TBC, disciplined to esp_timer)
    uint32_t id;         // 11- or 29-bit
    uint8_t  bus;        // ca_bus_t
    uint8_t  flags;      // CA_F_*
    uint8_t  len;        // payload bytes 0..64 (DLC already decoded)
    uint8_t  rsv;
    uint8_t  data[64];
} ca_frame_t;            // 80 bytes
```

**Arbitrary-length messages:** link frames are at most 64 B. Longer payloads go through ISO-TP (§3.8), which supports classic 4095 B and the ISO 15765-2:2016 32-bit escape length. The maximum is configurable (default 64 KB), backed by a PSRAM buffer pool.

### 3.5 HAL / OSAL
- `ca_hal_spi`: `transfer(dev, tx, rx, len)`, plus `gpio_intr_attach`, `time_now_us`.
  - **ESP backend**: `spi_master` on SPI2. Polling transactions for small transfers (lowest latency), DMA for ≥ 32 B. SCK = 17 MHz by default (≤ 0.85·SYSCLK/2 per the MCP2518FD errata; configurable).
  - **Emulator backend**: calls `mcp2518fd_emu_spi()` directly. Emulated INT lines raise the same callback as the real GPIO ISR.
- `ca_osal`: tasks, queues, mutexes, notifications, timers.
  - FreeRTOS backend for the device.
  - pthreads backend for the host, with an optional **virtual clock** for deterministic tests.

### 3.6 MCP2518FD driver (`components/mcp2518fd`)
- SPI instruction set: RESET, READ, WRITE, READ_CRC, WRITE_CRC, WRITE_SAFE. CRC-protected access for config registers. The silicon errata sheet is reviewed and each workaround gets a test ID.
- Bring-up:
  1. RESET.
  2. Poll OSC.OSCRDY.
  3. RAM init and ECC enable (ECCCON).
  4. IOCON: INT0 = TXIF, INT1 = RXIF.
  5. Bit timing.
  6. FIFO plan.
  7. Filters accept-all.
  8. TBC enable.
  9. Request mode.
- **Bit-timing calculator** (pure function, unit-tested). SYSCLK is 40 MHz. Nominal rates: 125k/250k/500k/1M at an 80 % sample point by default. Data rates: 1/2/4/5/8 M, with TDC auto-offset at ≥ 1 M.
- **RAM plan** (2 KB):
  - FD mode: TEF 8 × 12 B, TXQ 8 × 72 B, RX FIFO1 16 × 76 B (timestamped) ≈ 1.89 KB.
  - Classic mode: deeper queues (RX 32, TX 16).
- Modes: Configuration, Normal FD, Normal 2.0, Listen-only, Internal/External loopback, Restricted. Bus-off recovery with backoff. Error counters exported (TREC, BDIAG0/1).

### 3.7 MCP2518FD emulator, virtual bus, simulator (`components/sim`)
- **`mcp2518fd_emu`**: register-accurate model from the datasheet.
  - SFRs, CAN FD controller registers, 2 KB message RAM, FIFO head/tail and UA registers, REQOP/OPMOD transitions, interrupt flags with INT0/INT1 pin behavior, TBC.
  - Reset values and access rules come from the datasheet register tables, encoded as data, with a conformance test per register.
  - Fault knobs: SPI CRC errors, RX overflow, bus-off, error passive.
- **`vbus`**: virtual CAN bus between nodes.
  - Frame duration is computed from bitrate and stuff bits, so timing and load are realistic.
  - Arbitration by ID when multiple nodes are pending. ACK/no-ACK.
  - Configurable rate mismatch, so auto-baud is exercised.
- **`vecu` — simulated vehicle** on the CAN1 side:
  - ECUs: engine 0x7E0/0x7E8, transmission 0x7E1/0x7E9, ABS, BCM, EPB, SRS, TPMS (UDS, 11-bit; one 29-bit vehicle profile).
  - J1979 services 01/02/03/04/07/09/0A with a drive-cycle model for RPM, speed, coolant temp and so on.
  - UDS 0x10/0x11/0x14/0x19/0x22/0x2E/0x2F/0x31/0x3E, response-pending 0x78, and **0x27 seed/key with random seeds** (to test the "cannot replay" flag).
  - Multi-step **brake-bleed** and **EPB service-mode** routines that need specific sequences and timing.
  - **Background broadcast traffic**: about 80 IDs at 10–100 Hz with counters, checksums and drifting signals, to feed the heat map.
- **`vtool` — simulated scan tool** on CAN2: scripted sessions (read DTCs, clear DTCs, brake bleed, EPB service). These drive LEARN end to end.
- **Scenarios**: selected at runtime from the console or the app's dev panel. Examples: `idle`, `drive_cycle`, `abs_fault`, `tool_brake_bleed`, `fd_vehicle`, `bus_off_storm`. Later: `candump_replay:<file>` once real logs exist.

### 3.8 Protocol stack (`isotp`, `diag`)
- **ISO-TP**: SF/FF/CF/FC, classic and FD (SF up to 62 B, escape lengths), BS/STmin both directions, N_As/N_Ar/N_Bs/N_Cr timers, padding policy. Multiple concurrent channels. Passive mode reassembles bridged traffic for learn and decode without sending FCs.
- **OBD-II (J1979)**: functional request 0x7DF / 0x18DB33F1, responses 0x7E8–0x7EF / 0x18DAF1xx. Supported-PID discovery, readiness (01/01, 01/41), DTCs stored/pending/permanent (03/07/0A), clear (04), freeze frame (02), VIN/CALID/ECU name (09).
  - The device returns raw bytes plus light structure. PID formulas and DTC text decode in the app, to keep firmware small and the tables updatable.
- **UDS client**: session control, tester present, ReadDTCInformation 0x19 (02, 04, 06), Clear 0x14, ReadDataByIdentifier 0x22 (F190 VIN, F187/F18C IDs).
- **Module discovery**: probes common physical pairs (11-bit `0x7E0–0x7E7`, and `0x700–0x7F7` ↔ `+8`), plus 29-bit `0x18DA xx F1`. Results become the per-vehicle module map, labelled from the address tables and overridable in the app.
  - Known limitation: vehicles with a security gateway (some post-2018 makes) block non-OBD modules from the OBD port. The app surfaces this.

### 3.9 Operating modes

| Mode | CAN1 (vehicle) | CAN2 (tool) | Notes |
|---|---|---|---|
| `IDLE` | listen-only | listen-only | power-on default. Auto-baud runs here. |
| `PASS_THROUGH` | normal | normal | bridge plus rules. Default policy PASS. |
| `LEARN` | normal | normal | PASS_THROUGH plus the recorder tags a session. Transcript streams to the app. |
| `SCANNER` | normal, device is tester | listen-only or off | built-in scanner functions |
| `ROUTINE` | normal, device is tester | forwarding from tool suspended | running a stored routine |

- Transitions are commanded by the app.
- Auto-transition IDLE → PASS_THROUGH happens when traffic is detected on CAN2 (configurable).
- SCANNER and ROUTINE **refuse to start while the tool side is active** unless the user confirms "suspend scanner traffic", to avoid two testers on one bus.

### 3.10 Bridge & MITM rules
- Rule: `{dir: V→T | T→V | both, id, mask, ext, optional match on [byte offset, value, mask] with ISO-TP-aware offset (e.g. UDS SID), action PASS | BLOCK, counter}`.
- Evaluation: an exact-ID hash table, then an ordered masked list (max 64), then the default policy. Target ≤ 10 µs.
- **ISO-TP-aware blocking**: when a First Frame is blocked, its Consecutive Frames and the opposite side's Flow Control are blocked too, so neither side is left with a half-open transfer.
- App presets:
  - **Read-only scanner**: blocks 0x2E, 0x2F, 0x31, 0x14, 0x04, 0x27, 0x11, 0x34–0x37 and 0x3D toward the vehicle.
  - Block clear-DTC.
  - Block a specific module.
- Latency budget: RX-INT to TX-request p99 **< 1 ms** at 500k classic (the spec limit is 5 ms). Instrumented continuously and reported in `BusStats`.

### 3.11 Auto-baud
- Runs per bus, in listen-only mode.
- Nominal rate: try 500k → 250k → 1M → 125k. Accept a rate after N valid frames with no error-counter increments within a timeout.
- Data phase: if FDF+BRS frames show errors, step through 2M → 4M → 5M → 1M → 8M (capped by H2).
- Results are stored per vehicle (keyed by VIN) for fast reconnects.
- A rate mismatch between buses in PASS_THROUGH raises a warning event.

### 3.12 Learn & smart-routine engine
1. **LEARN** records both directions with timestamps. The device streams the transcript live to the app. An on-device ring keeps the last 60 s as a safety net.
2. **Compile (app side, `@canadjust/core`)**:
   - Reassemble ISO-TP.
   - Classify UDS/KWP services.
   - Pair requests with responses.
   - Detect tester-present cadence, session changes, polling loops (repeated 0x31 03 / 0x22 until a value changes), and long human-driven gaps, which become "prompt the user" steps.
   - Detect 0x27 → mark `REQUIRES_SECURITY_ACCESS`. Detect writes/routines → mark `MODIFIES_VEHICLE`.
   - The user reviews and edits the steps, names the routine, assigns a system tab, and adds prompts and preconditions.
3. **Routine binary (`RTN1`)**, stored at `/veh/<VIN>/rtn/<uuid>.rtn`:
   - Header: magic, version, uuid, name, system, flags, vehicle match (VIN pattern plus optional ECU-identity checks via 0x22), preconditions (e.g. speed = 0, engine off/on).
   - Constant pool.
   - Bytecode:
     - `SEND_RAW`, `ISOTP_REQ(tx, rx, payload, expect pattern/mask, timeout, on_nrc)`
     - `WAIT`, `TP_START/STOP`, `PROMPT(text, choices)`
     - `CAPTURE(var ← response bytes)`, `SEND_TEMPLATE(vars)`
     - `JUMP / JUMP_IF / LOOP`, `PROGRESS`, `RESULT`
     - `REPLAY_SEGMENT` (raw, timing-faithful fallback)
4. **VM safety**:
   - Bounded steps, a watchdog, and user abort.
   - **Always** runs cleanup: stop tester present, then 0x10 01 to return to the default session.
   - Preconditions checked live (speed PID = 0 before any brake/EPB routine).
   - Routines flagged `REQUIRES_SECURITY_ACCESS` show a blocking warning: they will run only up to the 0x27 step and then stop with an explanation.
5. **Sharing**: `.cadj` package. A JSON manifest (author, vehicle, system, flags, firmware compat) plus the RTN1 binary, editable step source, and the original transcript, signed with the author's app key (Ed25519). Imports show provenance and flags before uploading to the device.

### 3.13 Device ↔ app protocol
- **Schema**: `can-adjust_fw/proto/canadjust.proto` (protobuf). nanopb on the device, `@bufbuild/protobuf` (pure TS) in the app. `protocol_version` is negotiated in `Hello`.
- **Envelope**:
  - Before auth: `u8 kind=PLAIN | payload` (only Hello, PairStart/PairFinish, AuthChallenge).
  - After auth: `u8 kind=SEALED | u64 counter | AES-128-GCM(payload) | tag16`, with separate keys per direction.
- **Message families**:
  - `sys`: Hello, Status, Diagnostics (heap, tasks, temperature), DeviceLog stream, Reboot, FactoryReset, SetTime.
  - `pair`: PairStart, PairFinish, AuthChallenge/Response, ListClients, RevokeClient.
  - `conn`: GetProfile, SetProfile(Connected | BtOnly), ScanWifi, AddWifi(ssid, psk, prio), ForgetWifi, ListWifi (SSIDs only, never passwords), SetPolicy.
  - `bus`: GetBusConfig, SetBusConfig, AutoBaud, BusStats event.
  - `mode`: SetMode, GetRules, SetRules, RuleHits event.
  - `stream`: Subscribe/Unsubscribe{frames(filter, sample), id_stats, signals}, FrameBatch, IdStatsDelta, SignalSamples, DropReport.
  - `diag`: ScanModules, ReadVin, ReadReadiness, ReadDtc(module | all), ClearDtc, ReadFreezeFrame, PollPids(list, rate), RawUds(target, bytes).
  - `learn`: StartLearn, StopLearn, TranscriptChunk event.
  - `routine`: ListVehicles, ListRoutines(vin), PutRoutine (chunked), GetRoutine, DeleteRoutine, RunRoutine, RoutineEvent(step, progress, prompt), RoutineInput, AbortRoutine.
  - `ota`: OtaBegin(size, sha256, sig), OtaChunk, OtaEnd, OtaPull(url) (Connected profile only), OtaConfirm.
- **FrameBatch body** (packed bytes inside protobuf):
  - Header: `{u64 base_ts, u32 seq, u16 count, u16 dropped}`.
  - Record: `u8 flags | u8 bus | u32 id | u8 len | u24 ts_offset_us | data[len]`, i.e. 10 B + payload.
- **Framing per transport**:
  - **BLE**: custom 128-bit service `5CA1AB1E-CA0D-4D57-9A4E-000000000000` (AGENT.md's `0000AA00-…-00805F9B34FB` sits in the Bluetooth SIG base range and must not be used). Characteristics: `…0001` RX (write without response), `…0002` TX (notify), `…0003` INFO (read: device id, fw version, profile, IP if on Wi-Fi). Records are `u16 len | bytes` over the ordered notify/write stream. MTU 247 + LE 2M PHY + data length extension requested. Works at MTU 23 too.
  - **WebSocket**: `ws://<device>.local:8730/v1`, one binary WS message per record. Encryption is app-layer (the same envelope), so there are no TLS certificates to manage on a LAN.
  - **Serial**: COBS + CRC16 framing on USB-Serial-JTAG, multiplexed with the text console by a sync byte.

### 3.14 Pairing, security, connectivity
- **Pairing window** is open when the device has no bonded clients, or after the BOOT button is held for 3 s (open for 120 s, announced on the console).
- **BLE link**: LE Secure Connections, "Just Works" bonding (simple, as requested). **Application layer**:
  1. X25519 ECDH.
  2. HKDF → a 32-byte long-term client key, stored in encrypted NVS on the device and in the Keychain/Keystore via Exact's `secret.keep` in the app.
  3. Every later connection (any transport) does HMAC challenge-response, then derives session keys.
- **Wi-Fi credentials** are sent only inside a sealed session. On the device they are stored in **NVS encryption (HMAC eFuse scheme)**, enabled from day one, including on the devkit. This burns one eFuse key block, which is irreversible but harmless.
  - Flash encryption and Secure Boot v2 are enabled for release builds in Phase 3.
- **Connectivity profile**, set during pairing and changeable later:
  - **Connected**: Wi-Fi allowed, OTA by app push or device pull.
  - **Bluetooth-only**: Wi-Fi radio never started; OTA pushed through BLE by the app.
- **`conn_mgr` state machine** (Connected profile):
  1. Boot: BLE advertising.
  2. If networks are configured: scan, then connect by priority (15 s per attempt).
  3. On success: mDNS `_canadjust._tcp` + WS server, and the IP goes into the INFO characteristic.
  4. On failure or loss: back to BLE only, retrying Wi-Fi with exponential backoff (30 s → 10 min).
  - BLE stays connectable at a low advertising duty cycle as the discovery and fallback channel.
- **App transport selection**: prefer WS when the device reports an IP and mDNS/ping works, otherwise BLE. Upgrades and downgrades happen in the background without losing the session. Manual override is available.

### 3.15 OTA
- Images are signed with ECDSA-P256 by CI. The device verifies the embedded public key and SHA-256 before `esp_ota_set_boot_partition`.
- `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE`: a new image marks itself valid only after the CAN controllers init, storage mounts and a transport is up. Otherwise it rolls back on the next reboot.
- Release channel: a manifest JSON on GitHub Releases (see Q3). Expected BLE push time is 30–90 s for about 1.5 MB.

### 3.16 Throughput budget (to verify in M1.7)

| Path | Expected capacity | Policy |
|---|---|---|
| CAN bus 500k classic, 100 % load | ≈ 4,000 frames/s per bus | |
| BLE (2M PHY, MTU 247) | ~50–100 KB/s ≈ 2–5k classic frames/s | Heat map and dashboard use **IdStatsDelta at 20 Hz** (small, always fits). The full frame stream is best-effort, filterable, with drop counters. Logs record gaps. |
| Wi-Fi WS | > 1 MB/s | full stream on both buses, including FD |

The app recommends Wi-Fi or USB for complete logs at high bus load.

### 3.17 Console (USB serial)
`status`, `mode`, `bus`, `rules`, `stats`, `pair open`, `wifi …`, `sim scenario <name>`, `sim fault <…>`, `log level`, `ota info`, `selftest`. All status that would otherwise go on LEDs is shown here.

---

## 4. Test framework (Phase 1, extended in 2 and 3)

| Layer | Tooling | Runs where |
|---|---|---|
| Unit | Unity (C) on the host build, ASan + UBSan | CI (Linux + macOS) |
| Emulator conformance | register reset/access tables from the datasheet | CI |
| Driver ↔ emulator | full MCP2518FD driver against the emulator: init, modes, FIFO wrap, overflow, bus-off, CRC errors | CI |
| Protocol stack | ISO-TP (all frame types, FD, escape lengths, BS/STmin, every timeout), OBD/UDS parsers, rule engine, bit-timing calculator, routine VM, RTN1 loader | CI |
| Fuzzing | libFuzzer: proto decoder, ISO-TP reassembler, RTN1 loader, rule parser | CI (short), nightly (long) |
| Integration (sim) | vehicle + tool + full core on a virtual clock: bridge correctness, latency, learn → compile → replay reproduces the vehicle state change | CI |
| End-to-end | `@canadjust/core` client against the `host` build over WS: pairing, auth, streams, scanner, routines, OTA into a fake slot | CI |
| On-target | ESP-IDF unity test apps + pytest-embedded on the devkit (`devkit-sim`): real timing, PSRAM, NVS encryption; BLE tests via Python `bleak` from a Mac | local / optional self-hosted runner |
| Soak | 24 h `devkit-sim` at 80 % simulated load on both buses, with a client streaming | manual, before each release |

**GitHub Actions**:
- `fw-host` (build, unit, integration, sanitizers, short fuzz)
- `fw-idf` (build all variants in the `espressif/idf` container, size report and slot-budget gate)
- `app-core` (`bun test`)
- `app-e2e` (core ↔ host sim)
- `app-exact` (contract build + web tests on Linux; macOS runner for Apple builds once stable)
- `release` (signed firmware and manifest)

---

## 5. App (Phase 2) — specification

### 5.1 Exact facts that shape the design (verified in the repo)
- UI is written in **Contract** (`.contract`). Logic is in a **TypeScript data module** (`app.ts`, Hermes on native) that can import pure-JS npm packages.
- **No Bluetooth package exists** → one app native module:
  - `modules/apple/*.swift`: CoreBluetooth for iOS and macOS.
  - `modules/android/Module.kt`: Android BLE.
  - `modules/linux/*.rs`: Rust with `btleplug`, which also builds for Windows.
- Wi-Fi uses the `net.websocket local-network` grant. Discovery uses `@exact/local-network` (mDNS). Where mDNS is unavailable (Windows/Linux packages report unavailable), fall back to the IP from the BLE INFO characteristic, or manual entry.
- USB dev connection uses `@exact/serial` (desktop and web, not iOS).
- Storage uses Exact SQLite + files. Secrets use `secret.keep`. Charts and the heat map use **Canvas 2D** (all hosts).
- **Risk**: Exact is pre-1.0 and changes daily. Windows is early (painted controls, no OTA store). Mitigations:
  - Pin an Exact commit.
  - Keep all logic in a framework-free `@canadjust/core`.
  - Start Phase 2 with a time-boxed spike (M2.0) as a go/no-go gate.

### 5.2 Package layout
```
can-adjust_app/
  package.json              bun workspace
  packages/core/            @canadjust/core — no Exact imports
    proto/ (generated)  session/ (X25519, HKDF, AES-GCM via @noble/*)  transport/ (interface + WS + serial + BLE-bridge)
    model/ (frame store, id-stats, signals)  decode/ (OBD PIDs, DTC db, DBC parser, manual signal defs)
    routines/ (transcript analyzer, compiler → RTN1, .cadj packager)  logging/ (writers: candump, CSV, Vector ASC, SavvyCAN CSV)
    test/  (bun test; fixtures shared with firmware)
  app/                      Exact app: *.contract, app.ts, app.test.contract, modules/{apple,android,linux}
  assets/dtc.json           from the gist, plus a user-definitions overlay in SQLite
```

### 5.3 Screens
1. **Onboarding & pairing**: scan → choose device → "hold the button for 3 s" → paired → pick profile (Connected / Bluetooth-only) → optional Wi-Fi setup (device-side scan list, password sent sealed) → done.
2. **Home / Dashboard**:
   - Connection chip (BLE/Wi-Fi/USB, RSSI).
   - Mode switcher.
   - Per-bus cards: bitrate, FD, load %, error state, bridge latency.
   - **User-configurable widgets**: gauge, big number, sparkline, bar. Each widget binds to an OBD PID, a DBC signal or a manual signal.
3. **Live → Heat map**:
   - Grid of IDs per bus (filter: vehicle / tool / both). Brightness = recency, hue = rate.
   - Changed bytes pulse.
   - Sort by ID, rate or last-seen.
   - Tap a cell → detail sheet: rate and jitter, count, last N payloads, bit-flip visualizer, decoded signals, and actions (*Add to dashboard*, *Graph*, *Define signal*, *Block rule*).
4. **Live → Trace**: virtualized scrolling frame list, filters, pause, and ISO-TP/UDS decoded view.
5. **Graphs**: multi-signal time plot, zoom/pan, cursors, follow-live.
6. **Logging**: start/stop with filters, session metadata (vehicle, notes), sessions list, export and share. Gaps from dropped frames are marked.
7. **Scanner**:
   - Vehicle: VIN, with optional online NHTSA vPIC decode.
   - Readiness monitors.
   - Modules list → per-module DTCs (stored/pending/permanent, description, freeze frame).
   - Clear DTCs (confirm).
   - Live data (PID picker → dashboard).
8. **Functions (routines)**:
   - Per-vehicle catalog with system tabs: ECU, TCM, ABS, BCM, TPMS, HVAC, PDU, BODY, OTHER.
   - Run view: step list, progress, prompts, abort, result.
   - Flags such as security access and modifies-vehicle are shown up front.
9. **Learn wizard**: choose vehicle/system/name → start (pass-through) → live transcript → stop → analyzed steps with annotations → edit → save to device. Import/export `.cadj`.
10. **Rules (MITM)**: default policy, rule list per direction, presets, live hit counters.
11. **Device**:
    - Firmware and OTA.
    - Profile and Wi-Fi networks.
    - Paired clients.
    - Bus config and auto-baud.
    - Device log console.
    - **Dev/sim panel** (visible for sim builds): scenario picker, fault injection.

### 5.4 UI performance rules
- The core aggregates state at **≤ 30 Hz** for Contract. Per-frame events never cross into the UI.
- Heat map, graphs and gauges are Canvas 2D views redrawn from snapshot buffers.
- Trace uses Exact's virtualized lists.

---

## 6. Phased milestones

### Phase 1 — Firmware (can-adjust_fw)

| M | Deliverable | Acceptance |
|---|---|---|
| 1.0 | Scaffold: IDF pin, variants, partitions, console, CI skeleton. **Rewrite AGENT.md/README** to match the netlist and this plan. | All variants build in CI. `devkit-sim` boots and the console works. |
| 1.1 | `ca_common` (frame, rings, errors), HAL/OSAL, host build, Unity harness | host tests green under sanitizers |
| 1.2 | MCP2518FD emulator + driver + bit-timing calculator | driver ↔ emulator suite green, including fault cases |
| 1.3 | vbus, sim vehicle/tool, scenarios, `can_io`, timestamps, stats, auto-baud | auto-baud finds every configured rate in sim. Stats are correct at 80 % load. |
| 1.4 | Bridge, modes, rules (ISO-TP-aware block), latency instrumentation | sim p99 processing < 1 ms. Rule tests green. |
| 1.5 | ISO-TP, OBD-II scanner, UDS client, module discovery | the scanner reads everything from `vecu` including multi-frame VIN and DTCs |
| 1.6 | Proto + dispatcher, secure session, transports (serial → WS → BLE), pairing, `conn_mgr`, encrypted Wi-Fi creds | e2e pairing/auth over all three transports on the devkit. Wi-Fi fallback works when the AP is turned off. |
| 1.7 | Streams: FrameBatch, IdStatsDelta, PID polling, drop accounting | measured BLE/WS throughput recorded in §3.16 |
| 1.8 | LEARN recorder, RTN1 format + VM + storage. (The compiler is built in `@canadjust/core`, started early because the firmware tests need it.) | `vtool` brake bleed → learn → compile → replay reproduces the `vecu` state. 0x27 is flagged. |
| 1.9 | OTA push/pull, signing, rollback | a bad image rolls back. BLE and WS updates both succeed. |
| 1.10 | Hardening: fuzz corpus, 24 h soak, memory/stack audit, docs | no crashes or leaks. Image ≤ 95 % of slot. |

A reference CLI (`bun` script on `@canadjust/core` plus Python `bleak` for BLE) can drive the device before the app exists.

### Phase 2 — Apps (can-adjust_app)

| M | Deliverable |
|---|---|
| 2.0 | **Exact spike (go/no-go)**: pin commit. BLE native module on macOS + iOS, WS to the host sim, Canvas heat map with 300 IDs at 60 fps, 2k frames/s through the TS module. |
| 2.1 | `@canadjust/core`: proto, session crypto, transports, models. CI e2e against the host sim. |
| 2.2 | Onboarding, pairing, profile, Wi-Fi setup, device settings |
| 2.3 | Heat map, trace, ID detail |
| 2.4 | Signals (PIDs, DBC import, manual), dashboard widgets, graphs |
| 2.5 | Logging + exports |
| 2.6 | Scanner screens (VIN, readiness, modules, DTCs + gist library + user definitions, freeze frame, clear, live data) |
| 2.7 | Learn wizard, routine editor, run UI, `.cadj` import/export/share |
| 2.8 | MITM rules UI + presets |
| 2.9 | OTA UI + release pipeline |
| 2.10 | Platform rollout: macOS + iOS → Android → Windows/Linux (Rust BLE) → web (WS/serial only) |

### Phase 3 — Validation on the real PCB

1. **Bring-up**:
   - rails, crystals, SPI read of OSC/OSCRDY, RAM ECC self-test, INT0/INT1 lines
   - internal then external loopback
   - TDC tuning against the TD501MCANFD
   - termination check (H1), isolation check
2. **Same test suites, real HAL**: `pcb` variant runs the driver/bridge HIL suite with a CAN1↔CAN2 harness plus a USB-CAN adapter as reference node.
3. **Bench vehicle**: a second board (or the devkit + transceiver) flashed with a `sim-ecu` build runs `vecu` on a real bus.
4. **Performance**: bridge latency measured with a logic analyzer at 500k classic and FD 2M/5M, 80 % load on both sides; BLE/Wi-Fi throughput.
5. **Vehicle tests**: scanner functions on at least 3 vehicles (incl. one 29-bit or FD vehicle if available); learn a real procedure with a real scan tool and replay it.
6. **Robustness**: 24 h in-car soak, cranking brown-out, thermal, hot-plug of the scan tool.
7. **Release security**: flash encryption (release mode) + Secure Boot v2 process, pairing-window abuse tests.

---

## 7. Open questions / risks (non-blocking for M1.0–1.5)

| # | Item | Default if unanswered |
|---|---|---|
| Q1 | **H1 CAN2 termination**: add a (switchable) 120 Ω on the scanner side? | Assume a GPIO-switchable split termination on GPIO3 |
| Q2 | Exact devkit SKU (WROOM-1-N8R8 / N16R8 / …) | detect with `esptool chip_id` at M1.0 |
| Q3 | OTA release hosting: public GitHub Releases or a private server? | public GitHub Releases manifest |
| Q4 | Community catalog of `.cadj` routines (server) — in scope later? | file/share-sheet only for now |
| Q5 | Will a USB-CAN adapter (PCAN, CANable) be available for Phase 3? | plan assumes one CANable 2.0 |
| Q6 | License of the DTC gist is unstated; confirm before any commercial distribution | bundle for personal/dev use |
| R1 | Exact pre-1.0 churn; Windows maturity | pinned commit, framework-free core, M2.0 gate |
| R2 | Security gateways block module access on some vehicles | detect and explain in the UI |
| R3 | Safety-critical routines (brakes, EPB) | preconditions, explicit confirmations, guaranteed cleanup, abort always available |
