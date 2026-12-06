# can-adjust

An OBD-II man-in-the-middle hardware device that intercepts CAN bus traffic between a vehicle and a diagnostic scanner, learns diagnostic routines on the fly, and replays them autonomously via a Bluetooth-connected iPhone app.

---

## What It Does

```
[Vehicle OBD-II Port] ←→ [can-adjust PCB] ←→ [Scan Tool]
                                 ↕
                          [iPhone App via BLE]
```

The device physically sits between the car's OBD-II port and any external scan tool. It:

- **Listens** — records all CAN frames exchanged between vehicle and scanner during a live session
- **Learns** — associates a named routine (e.g. "read ABS fault codes", "live O2 sensor data") with the exact frame sequence observed
- **Drives** — when no scan tool is connected, re-executes stored routines autonomously and surfaces results over BLE
- **Routes** — in pass-through mode, transparently bridges both CAN buses while silently capturing everything

---

## Project Goals

1. Dump firmware from a cheap commodity OBD-II scanner to understand the raw frame sequences used for reading DTCs and live PIDs — without paying for Autel/dealer-level tools.
2. Build a general-purpose CAN frame recorder + playback engine that works across makes/models.
3. Expose control of the device entirely through a native iPhone app over BLE — no laptop required in the field.
4. Keep the hardware small enough to leave plugged in under the dash without blocking the port.

---

## Hardware Summary

| Block | Part | LCSC | Notes |
|---|---|---|---|
| MCU + BLE | ESP32-S3-WROOM-1-N8R8 | C2913201 | Dual-core 240 MHz, 8MB flash, 8MB PSRAM, BLE 5.0 |
| CAN controller 2 | MCP2518FD | via SPI | Second independent CAN bus; ESP32-S3 has only one TWAI peripheral |
| CAN transceiver — vehicle | ISO1042DWVR (TI) | C2671714 | Integrated CAN + 5000 Vrms isolation, ±70V bus fault |
| CAN transceiver — scanner | TCAN1051HVDR (TI) | C130130 | AEC-Q100, ±70V bus fault, VIO pin for 3.3V logic |
| OBD-II connectors | J1962F + J1962M 90° TH | Jiatel / obd2plugs | Female (vehicle) + Male (scanner), right-angle PCB mount |
| Input protection | SMBJ16A TVS + AO3401A P-FET | C8542 / C15127 | Load dump clamp (40V) + reverse polarity protection |
| Buck regulator 12V→5V | AP63203Q (Diodes Inc, AEC-Q100) | C191023 (WU) | 32V input, 2A, 22µA Iq — TVS clamps load dump before it |
| LDO 5V→3.3V | AP2112K-3.3TRG1 | C51118 | 600mA, 55µA Iq, enable pin for power sequencing |
| Isolated DC-DC | B0505S-1WR3 (Mornsun) | C434686 | 5V→5V isolated 1W for ISO1042 secondary side |
| Storage | ESP32-S3 on-module 8MB | — | ~6MB free after firmware; fits 600+ routines |
| Storage (expansion) | W25Q128JVSIQ (Winbond) | C97521 | 16MB QSPI NOR, **DNP footprint** — populate if needed |
| Form factor | 65 × 38 mm, 2-layer FR4 | — | Fits OBD-II pass-through dongle enclosure |

> **Key architecture note:** The ESP32-S3 has only **one** built-in CAN peripheral (TWAI). A second CAN controller (MCP2518FD via SPI) is required for true man-in-the-middle operation across two independent buses.

Full component rationale, schematic topology, layout rules, and trade-offs: see [DESIGN_SPEC.md](DESIGN_SPEC.md).

---

## Repository Layout

```
can-adjust/
├── README.md           — this file
├── DESIGN_SPEC.md      — hardware architecture, BOM, layout rules
├── AGENT.md            — AI assistant context and project conventions
├── hardware/
│   ├── schematic/      — KiCad .kicad_sch files
│   ├── pcb/            — KiCad .kicad_pcb layout
│   ├── bom/            — interactive BOM export
│   └── fab/            — Gerbers, drill files, pick-and-place
├── firmware/
│   ├── main/           — ESP-IDF application
│   ├── components/     — CAN driver, BLE GATT server, routine engine
│   └── tools/          — firmware extraction helpers, frame analyzers
└── app/
    └── ios/            — Swift/SwiftUI iPhone app
```

---

## Quickstart (for contributors)

### Hardware

1. Install **KiCad 8** or later.
2. Open `hardware/schematic/can-adjust.kicad_sch`.
3. Run ERC — all errors must be resolved before layout.
4. Open `hardware/pcb/can-adjust.kicad_pcb` for layout.
5. Generate Gerbers to `hardware/fab/` using the JLCPCB preset.

### Firmware

```bash
# Requires ESP-IDF v5.2+
cd firmware
idf.py set-target esp32s3
idf.py build
idf.py -p /dev/ttyUSB0 flash monitor
```

### iPhone App

```bash
cd app/ios
open can-adjust.xcodeproj
# Requires Xcode 16+, iOS 17+ deployment target
```

---

## Protocol Stack

```
Physical:    CAN 2.0B HS (500 Kbps) — ISO 15765-4
Transport:   ISO-TP (ISO 15765-2) — segmentation/reassembly
Application: OBD-II (SAE J1979) — PIDs, DTCs, live data
             UDS (ISO 14229)     — advanced routines (ECU reset, coding)
BLE:         GATT custom service — routine management, live stream
```

---

## License

MIT — hardware design files (schematic, PCB) are additionally released under CERN-OHL-P v2.
