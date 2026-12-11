# can-adjust

An OBD-II **man-in-the-middle** for CAN / CAN FD: it sits between a vehicle and a
scan tool, bridges and filters the traffic, learns the scan tool's procedures,
replays them on its own, and works as a standalone scanner — controlled from
phone and desktop apps over Bluetooth LE or Wi-Fi.

```
[Vehicle OBD-II] ←CAN1→ [can-adjust: ESP32-S3 + 2× MCP2518FD] ←CAN2→ [Scan tool]
                                   ↕ BLE / Wi-Fi WebSocket / USB serial
                         [iOS · Android · macOS · Windows · Linux apps]
```

| | |
|---|---|
| Pass-through | bridges both buses (classic + FD, auto-baud), logs everything, p99 bridge latency < 1 ms (sim) |
| Rules | pass/block by direction, ID/mask and payload (ISO-TP aware: blocks a whole multi-frame message) |
| Scanner | VIN, readiness, OBD + UDS DTCs per module, clear, live PIDs, module discovery (11/29-bit) |
| Learn + replay | records a scan-tool session, compiles it to a routine (polling, tester-present, prompts), replays without the tool; SecurityAccess (0x27) steps stop with an explanation |
| Catalog | signed `.cadj` routine packages, contributed by pull request (`../catalog`) |
| Connectivity | pairs over BLE; prefers configured Wi-Fi, falls back to BLE; signed OTA updates |

Status, phases and specification: [`docs/IMPLEMENTATION_PLAN.md`](docs/IMPLEMENTATION_PLAN.md).

## Quick start (no hardware)

```bash
# 1. host build: firmware core + MCP2518FD emulators + simulated car and scan tool
cmake -S host -B build-host -G Ninja && cmake --build build-host
ctest --test-dir build-host                         # 6 suites, 93 tests
./build-host/can-adjust-sim --scenario tool_idle    # ws://localhost:8730/v1, type 'help'

# 2. talk to it
python3 -m venv tools/.venv && tools/.venv/bin/pip install -r tools/requirements-client.txt
tools/.venv/bin/python tools/ca_client.py pair --connected
tools/.venv/bin/python tools/ca_client.py vin
tools/.venv/bin/python tools/ca_client.py monitor 10
# or the TypeScript client: cd ../can-adjust_app && bun install && bun packages/core/src/cli.ts status
```

Scenarios: `idle`, `drive_cycle`, `abs_fault`, `tool_read_dtcs`, `tool_clear_dtcs`,
`tool_brake_bleed`, `tool_epb_service`, `tool_oil_reset`, `tool_idle`,
`fd_vehicle`, `ext29`, `baud250`, `bus_errors`, `silent`.

## Firmware (ESP-IDF v5.5.6)

```bash
. ~/esp/esp-idf-v5.5.6/export.sh
# dev kit (Freenove ESP32-S3-WROOM N8R8) running the simulator
idf.py -B build-devkit -D SDKCONFIG=build-devkit/sdkconfig \
       -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.devkit-sim" build
idf.py -B build-devkit -p /dev/cu.usbmodemXXXX flash monitor
# the can-adjust PCB
idf.py -B build-pcb -D SDKCONFIG=build-pcb/sdkconfig -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.pcb" build
# bench vehicle (runs vecu on a real MCP2518FD bus, default CAN1, scenario drive_cycle)
idf.py -B build-sim-ecu -D SDKCONFIG=build-sim-ecu/sdkconfig \
       -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.sim-ecu" build
idf.py -B build-sim-ecu -p /dev/cu.usbmodemXXXX flash monitor
```

> **`sim-ecu` hardware note:** `sdkconfig.defaults.sim-ecu` targets a second
> `can-adjust` PCB (2 MB quad PSRAM) running `vecu` on CAN1. To run on an
> octal-PSRAM dev kit wired to an external MCP2518FD + transceiver, override
> `CONFIG_SPIRAM_MODE_OCT=y` (and pin map / `CONFIG_CA_SIM_ECU_SCENARIO` in
> `menuconfig` if needed).

> **First boot burns one eFuse key block** (BLOCK_KEY5) to derive the NVS
> encryption key that protects Wi-Fi credentials and pairing keys. This is
> irreversible but does not affect anything else on the chip.

Pair: the device is in pairing mode until the first client pairs; afterwards
hold **BOOT for 3 s** (or type `pair` on the console) to open a 120 s window.

```bash
tools/.venv/bin/python tools/ca_client.py scan                       # BLE
tools/.venv/bin/python tools/ca_client.py --ble <address> pair --connected
tools/.venv/bin/python tools/ca_client.py --ble <address> wifi-add MySSID MyPass 1
tools/.venv/bin/python tools/ca_client.py --ws ws://ca-xxxxxx.local:8730/v1 status
tools/.venv/bin/python tools/ca_client.py --serial /dev/cu.usbmodemXXXX status
```

Serial console commands: `help status mode term pair clients log scenario scenarios tool fault reboot factory-reset`.

## Layout

See [`AGENT.md`](AGENT.md). Protocol: [`docs/PROTOCOL.md`](docs/PROTOCOL.md) ·
routines: [`docs/ROUTINES.md`](docs/ROUTINES.md) · emulator:
[`docs/EMULATOR.md`](docs/EMULATOR.md) · tests: [`docs/TESTING.md`](docs/TESTING.md).

## License

MIT — hardware design files additionally CERN-OHL-P v2. nanopb (zlib), Unity
(MIT) and mbedTLS (Apache-2.0) keep their own licenses.
