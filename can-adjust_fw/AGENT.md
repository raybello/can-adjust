# AGENT.md — can-adjust AI Assistant Context

This file is read by AI coding assistants at the start of every session. It describes the project, its constraints, conventions, and what areas are sensitive.

---

## What This Project Is

**can-adjust** is a hardware + firmware + iOS app project. The hardware is a small PCB that sits physically between a vehicle's OBD-II port and a diagnostic scan tool, intercepting CAN bus traffic in both directions. It records diagnostic sequences ("routines"), names them, and can replay them autonomously via Bluetooth from an iPhone app — without a scan tool present.

It is **not** a generic CAN analyzer or a software-only project. The hardware design is the foundation everything else builds on.

---

## Repository Structure

```
can-adjust/
├── README.md           — project overview, quickstart
├── DESIGN_SPEC.md      — authoritative hardware spec (components, layout, BOM)
├── AGENT.md            — this file
├── hardware/
│   ├── schematic/      — KiCad .kicad_sch (source of truth for netlist)
│   ├── pcb/            — KiCad .kicad_pcb (layout)
│   ├── bom/            — generated BOM exports
│   └── fab/            — Gerbers + drill + pick-and-place for JLCPCB
├── firmware/
│   ├── main/           — ESP-IDF v5.2+ application entry point
│   ├── components/
│   │   ├── can_bridge/ — CAN1↔CAN2 transparent bridge + frame logger
│   │   ├── routine_engine/ — record, store, and replay frame sequences
│   │   ├── ble_gatt/   — GATT server, custom service, BLE event loop
│   │   └── mcp2518fd/  — SPI driver for MCP2518FD second CAN controller
│   └── tools/          — Python scripts: firmware extraction helpers, frame analysis
└── app/
    └── ios/            — Swift / SwiftUI iPhone app
```

---

## Hardware Architecture (read this before touching any firmware or schematic)

### Two independent CAN FD buses

Both CAN buses use **MCP2518FD** CAN FD controllers on a shared SPI bus. The ESP32-S3 TWAI peripheral is **not used** for either bus (it is classic CAN only). These are **independent buses with independent transceivers**:

| Bus | Controller | Transceiver | Side |
|---|---|---|---|
| CAN1 (vehicle) | MCP2518FD (U2, SPI CS GPIO10) | ISO1042DWVR (U3, isolated) | Vehicle / J1 |
| CAN2 (scan tool) | MCP2518FD (U8, SPI CS GPIO8) | ISO1042DWVR (U4, isolated) | Scan tool / J2 |

**Do not conflate them.** CAN1 and CAN2 are wired to completely separate 6-pin harness headers. They share only the MCU — not ground, not any signal line. Both controllers have their own 40 MHz crystal.

### Isolation boundary

The MCU is an **isolated island**. Both CAN buses are **galvanically isolated** from the MCU by the two ISO1042s, and the island supply is isolated by U7 (B0505S-2WR3). There are two separate ground domains:

- **ISO_GND** — ESP32-S3, both MCP2518FDs, 3.3 V LDO, ISO1042 logic sides, isolated DC-DC output
- **BUS_GND** — vehicle and scan tool, input protection, 5 V buck, ISO1042 bus sides, isolated DC-DC input

The scan tool is **not self-powered**: J2.1 receives protected vehicle 12 V through F2, so it shares BUS_GND with the vehicle. The MCU, not the tool, is the isolated domain.

The isolation barrier must never be bridged in software (it's a hardware-only boundary). There is no ESP32 TWAI path in v0.2; the firmware sees CAN frames only over SPI from the two MCP2518FDs.

### Operating modes (firmware concern)

```
PASS_THROUGH  — CAN1 ↔ CAN2 bridged; all frames logged
LEARN         — PASS_THROUGH + record frames tagged with a routine ID
SOLO          — CAN2 drives; CAN1 listens for responses; no scan tool connected
IDLE          — BLE advertising only; both CAN buses in listen-only mode
```

State transitions are BLE-commanded (app → device). The device starts in IDLE on power-up and transitions to PASS_THROUGH when a scan tool is detected (bus activity on CAN2 within 2 seconds of power-on) or to SOLO when the app commands a routine execution.

---

## Firmware Conventions

### Language and framework

- **C only** for ESP-IDF components. No C++.
- ESP-IDF v5.2 minimum. Use `idf_component_manager` for external dependencies.
- FreeRTOS tasks for concurrency — never block the main task.
- All CAN frame handling happens in ISR-deferred tasks (use `xQueueSendFromISR`).

### CAN frame representation

```c
typedef struct {
    uint32_t id;        // 11-bit standard or 29-bit extended
    bool     extended;
    bool     rtr;
    uint8_t  dlc;
    uint8_t  data[8];
    int64_t  timestamp_us;  // esp_timer_get_time()
    uint8_t  bus;       // 1 = vehicle (TWAI), 2 = scanner (MCP2518FD)
} can_frame_t;
```

This struct is the canonical representation across all components. Convert to it immediately on receive; convert from it immediately on transmit.

### Routine storage

Routines are stored in NVS (ESP-IDF Non-Volatile Storage) in a dedicated partition named `"routines"`. Each routine is a key-value pair:

- Key: `"rtn_XXXX"` where XXXX is a 4-hex-digit routine ID (0001–FFFF)
- Value: serialized `routine_t` struct (see `components/routine_engine/routine.h`)

Do not use SPIFFS or FAT for routine storage — NVS is atomic and wear-leveling-aware. The external W25Q128 flash chip (if populated) is reserved for large data exports; do not use it for runtime storage.

### BLE GATT service

Custom service UUID: `0000AA00-0000-1000-8000-00805F9B34FB`

| Characteristic | UUID suffix | Properties | Description |
|---|---|---|---|
| Frame stream | AA01 | Notify | Live CAN frames (binary, `can_frame_t` serialized) |
| Routine control | AA02 | Write | Commands: START_LEARN, STOP_LEARN, EXECUTE, DELETE |
| Routine list | AA03 | Read, Notify | JSON array of stored routine metadata |
| Device status | AA04 | Read, Notify | Current mode, bus activity flags |
| VIN | AA05 | Read | Last VIN read from vehicle (SAE J1979 Mode 09 PID 02) |

MTU negotiation: request 247 bytes (BLE 5.0 LE 2M PHY). If negotiation fails, fall back to 20-byte chunking with a custom fragmentation protocol in the frame stream characteristic.

### Timing constraints

- **Bridge latency:** < 5 ms from CAN1 receive to CAN2 transmit (or vice versa) in PASS_THROUGH mode. ISO-TP P2 timeout is 25 ms; the bridge must not cause timeouts.
- **Routine replay timing:** preserve original inter-frame gaps from recorded timestamps. Do not replay at maximum bus speed — the ECU may not accept requests faster than the original scan tool sent them.
- **BLE stream:** drop frames rather than backpressure the CAN bridge. BLE is observational, not control-path.

---

## iOS App Conventions

- Language: **Swift 5.9+**, SwiftUI, minimum deployment iOS 17.
- BLE: `CoreBluetooth` framework only. No third-party BLE libraries.
- The app does **not** connect to the internet. VIN lookup uses a local SQLite database of NHTSA VPIC data (bundled in the app bundle, updated annually).
- Routine slots are organized by vehicle system: `ECU`, `TCM`, `ABS`, `BCM`, `TPMS`, `HVAC`, `PDU`, `BODY`, `OTHER`. The app shows these as tabs on the routine management screen.

---

## What NOT to Do

- **Do not bridge CAN1 and CAN2 at the hardware level.** They must be electrically isolated from each other except through the MCU's software bridge. Connecting them at the schematic level defeats the entire architecture.
- **Do not add 120 Ω termination on the vehicle-side CAN traces.** The vehicle's ECU network is already terminated; double-terminating reduces the effective impedance to 60 Ω and corrupts frames.
- **Do not use GPIO 35–42 on the ESP32-S3 for user signals.** These are connected internally to the module's flash and PSRAM.
- **Do not place copper pours across the ISO1042 isolation boundary.** Maintain ≥ 4 mm clearance between PCB GND and Bus GND pours.
- **Do not use `mp2517fd` (the old Microchip part) in any firmware references.** The project uses MCP2518FD exclusively. Microchip marked MCP2517FD "not recommended for new designs."
- **Do not write files to the project directory** unless they belong in `hardware/`, `firmware/`, or `app/`. Do not create top-level analysis documents, notes, or scratchpad files.

---

## Key External References

| Resource | URL / Location |
|---|---|
| ESP-IDF TWAI driver | `https://docs.espressif.com/projects/esp-idf/en/stable/esp32s3/api-reference/peripherals/twai.html` |
| MCP2518FD ESP-IDF driver | `https://github.com/hyndex/MCP2518FD` |
| ISO1042 datasheet | TI product page, search "ISO1042" |
| ISO 15765-4 (OBD-II CAN) | SAE standard — defines 500/250 Kbps, 11/29-bit IDs |
| ISO 15765-2 (ISO-TP) | Defines segmentation/reassembly, P2 timeouts |
| SAE J1979 | OBD-II service modes and PID definitions |
| KiCad 8 | `https://www.kicad.org/` — schematic/layout tool |
| JLCPCB PCBA | `https://jlcpcb.com/` — target PCB fab + assembly |

---

## Design Decisions Log

| Decision | Rationale | Date |
|---|---|---|
| ESP32-S3 + MCP2518FD over STM32 + BLE module | BLE built-in reduces integration risk; dual-CAN via SPI is proven (LilyGo T-2CAN-FD) | 2026-10 |
| ISO1042 (integrated isolated transceiver) over ISO7721 + TCAN1051 | Fewer parts, better CMTI (85 vs 25 kV/µs), single LCSC line item | 2026-10 |
| AP63203Q + SMBJ16A over LMR36015-Q1 | AP63203Q is on JLCPCB; TVS dependency is manageable and cheap | 2026-10 |
| On-module flash (DNP external W25Q128) | 8MB on-module is sufficient for 600+ routines; avoids extra PCBA cost | 2026-10 |
| Pigtail for v0.1 prototype | J1962 connectors not stocked on LCSC; pigtail unblocks bringup | 2026-10 |
