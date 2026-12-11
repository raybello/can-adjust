# M1.10 Hardening Audit — Stack, Heap, PSRAM/Internal RAM, Fuzz & Soak

This document records the static and host-level hardening audit for `can-adjust_fw` targeting **ESP32-S3FH4R2** (4 MB flash, 512 KB internal SRAM, 2 MB quad PSRAM) and **Freenove ESP32-S3-WROOM-1 N8R8** (8 MB flash, 8 MB octal PSRAM).

---

## 1. FreeRTOS Task Stack & Core-Pinning Audit

Every FreeRTOS task created in `main/` and `components/ca_esp/` (plus ESP-IDF subsystem tasks configured in `sdkconfig.defaults`) is listed below with its stack size, core affinity, priority, worst-case call-chain analysis, and high-water guidance.

| Task | Source | Core | Prio | Stack (B) | Primary Call Chain & Stack Consumers | Audit Status |
|---|---|---:|---:|---:|---|---|
| `main` (`app_main`) | `sdkconfig.defaults` (`CONFIG_ESP_MAIN_TASK_STACK_SIZE`) | 0 | 1 | 8,192 | NVS init, LittleFS mount, `engine_create`, `svc_create`, Wi-Fi/BLE/serial start, 2 s OTA self-test | Pass — large structs allocated via `ca_big_alloc()` on PSRAM; exits after self-test |
| `engine` | `main/app_main.c:139` | 1 | 20 | 8,192 | `engine_poll()` → `mcp_rx/tx/tef` (`obj[76]`, `tx/rx[82]`), ISO-TP, `diag_poll()`, `rtn_step()`, bridge/rules | Pass — dedicated real-time core 1; no blocking calls; peak local frame buffers < 1 KB |
| `sim` *(sim variants only)* | `main/app_main.c:141` | 0 | 18 | 8,192 | `sim_world_advance()` → `vbus_advance()`, `mcp_emu_service()`, `sim_vehicle_step()`, `sim_tool_step()` | Pass — `sim_vehicle_t` and `sim_tool_t` live in PSRAM (`ca_big_alloc`); yields 1 tick/step for IDLE0 WDT |
| `service` | `main/app_main.c:143` | 0 | 10 | 8,192 | `svc_poll()` → nanopb encode, `sec_seal()`, frame batching, ID stats, NVS/LittleFS I/O | Pass — `s->req`, `s->out`, `s->enc`, `s->seal`, `s->payload`, `s->filebuf` all PSRAM-allocated |
| `button` | `main/app_main.c:144` | 0 | 5 | 2,048 | `gpio_get_level()` poll every 50 ms → `svc_open_pairing()` (mutex + timestamp set) | Pass — minimal call depth (< 512 B used) |
| `serial` | `components/ca_esp/src/serial.c:189` | 0 | 7 | 6,144 | USB-Serial-JTAG read, COBS decode, console command parser, `svc_on_record()` | Pass — `FRAME_CAP` (8 KB) COBS/tmp buffers allocated via `ca_big_alloc()` in PSRAM |
| `conn_mgr` | `components/ca_esp/src/wifi.c:383` | 0 | 6 | 4,096 | Wi-Fi scan/connect state machine, mDNS, NVS credential load | Pass — `wifi_ap_record_t` scan arrays heap-allocated, freed immediately |
| `ota_pull` *(transient)* | `components/ca_esp/src/ota.c:123` | 0 | 4 | 8,192 | `esp_https_ota` + mbedTLS TLS handshake + SHA-256 + ECDSA P-256 verify | Pass — mbedTLS working buffers placed in PSRAM (`CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC=y`); task deletes itself on completion |
| `httpd` (WebSocket) | `components/ca_esp/src/wifi.c:150` | 0 | 5 | 8,192 | `esp_http_server` WS frame RX → `ca_big_alloc(f.len)` → `svc_on_record()` | Pass — WS payload buffer allocated in PSRAM and freed after dispatch |
| `nimble_host` | `sdkconfig.defaults` (`CONFIG_BT_NIMBLE_HOST_TASK_STACK_SIZE`) | 0 | 21 | 8,192 | NimBLE GATT RX/TX callbacks → `svc_on_record()` | Pass — 32 KB BLE RX/TX reassembly buffers live in PSRAM (`ca_big_alloc`) |

### On-Target Stack High-Water Verification Procedure
On target hardware (`devkit-sim` or `pcb`), verify runtime stack headroom after 24 h soak by checking `uxTaskGetStackHighWaterMark()` (or `status` console output for internal/PSRAM free heap) and ensuring every task retains **≥ 1,024 B** of unused stack (≥ 512 B for `button`).

---

## 2. Internal RAM vs. PSRAM Placement Audit

`sdkconfig.defaults` enables `CONFIG_SPIRAM=y` and `CONFIG_SPIRAM_USE_CAPS_ALLOC=y` (meaning plain `malloc`/`calloc` uses **internal SRAM** by default, while `ca_big_alloc()` explicitly requests `MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT` with internal fallback).

### 2.1 Buffers That MUST Remain in Internal RAM (DMA / ISR / Real-Time)

| Component / Symbol | Location | Allocation / Attribute | Placement | Verified |
|---|---|---|---|---|
| SPI2 DMA TX/RX buffers (`s_ctx[0..1].tx`, `.rx`, 96 B each) | `components/ca_esp/src/hal_spi.c:60-61` | `heap_caps_malloc(XFER_MAX, MALLOC_CAP_DMA)` | **Internal DMA-capable SRAM** | Yes |
| CAN1/CAN2 INT1 RX GPIO ISR (`isr`) | `components/ca_esp/src/hal_spi.c:70,81` | `IRAM_ATTR` + `gpio_install_isr_service(ESP_INTR_FLAG_IRAM)` | **IRAM** (safe during flash/OTA erase) | Yes |
| `engine_notify_irq()` flag + `g_engine_task` handle | `components/ca_core/src/engine.c`, `main/app_main.c:34` | Static BSS / `xTaskNotifyGiveFromISR` | **Internal DRAM** | Yes |
| FreeRTOS mutexes (`ca_mutex_create`) | `components/ca_esp/src/platform.c:43` | `heap_caps_calloc(..., MALLOC_CAP_INTERNAL \| MALLOC_CAP_8BIT)` | **Internal SRAM** (required for FreeRTOS primitives) | Yes |
| Wi-Fi static/dynamic RX buffers (6 static, 16 dynamic) | `sdkconfig.defaults:36-37` | ESP-IDF Wi-Fi driver internal DMA pools | **Internal SRAM** | Yes |
| NimBLE `msys_1` mbufs (64 blocks) | `sdkconfig.defaults:29` | NimBLE controller/host pool | **Internal SRAM** | Yes |

### 2.2 Large Buffers Offloaded to PSRAM (`ca_big_alloc` / `CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC`)

| Component / Buffer | Location | Approximate Size | Placement |
|---|---|---:|---|
| `engine_t` + frame ring (4096) + learn ring (8192) + event/resp scratch | `components/ca_core/src/engine.c:711-720`, `common.c:189,247` | ~1.05 MB (rings + structs) | **PSRAM** |
| `idstats` hash table (`1024 × sizeof(idstat_t)`) | `components/ca_core/src/idstats.c:5` | ~96 KB | **PSRAM** |
| `diag_client` TX/RX/response buffers (`DIAG_MSG_MAX`, `DIAG_RESP_BUF`) | `components/ca_core/src/diag.c:92-94` | ~45 KB | **PSRAM** |
| `svc_t` + `req` + `out` + `enc` + `seal` + `payload` + `filebuf` (64 KB) | `components/ca_core/src/service.c:1476-1488` | ~120 KB | **PSRAM** |
| Routine VM image buffer (`vm->img`, up to `RTN_MAX_IMAGE`) | `components/ca_core/src/rtn.c:244` | ≤ 64 KB | **PSRAM** |
| BLE per-connection RX/TX reassembly buffers (`32 KB + 32 KB`) | `components/ca_esp/src/ble.c:218-219` | 64 KB / conn | **PSRAM** |
| USB serial COBS encode/temp buffers (`FRAME_CAP = 8192`) | `components/ca_esp/src/serial.c:68-69` | ~16.5 KB | **PSRAM** |
| WebSocket transient RX buffer (`f.len`) | `components/ca_esp/src/wifi.c:122` | ≤ 8 KB (transient) | **PSRAM** |
| mbedTLS TLS / X.509 / RSA working memory (OTA pull) | `sdkconfig.defaults:47-48` | ~40 KB (transient) | **PSRAM** |
| Simulator `sim_vehicle_t`, `sim_tool_t` *(sim variants only)* | `sim_vehicle.c:609`, `sim_tool.c:166` | ~20 KB | **PSRAM** |

### 2.3 Findings & Notes
- **No ISR or SPI DMA buffer touches PSRAM**: `hal_spi.c` explicitly uses `MALLOC_CAP_DMA` for SPI TX/RX bounce buffers and `IRAM_ATTR` + `ESP_INTR_FLAG_IRAM` for the GPIO interrupt handler.
- **OTA flash write buffer** (`components/ca_esp/src/ota.c:85`) uses a 4 KB internal `malloc(4096)` transiently during SHA-256 verification and frees it immediately before returning.
- **2 MB quad PSRAM budget (PCB `ESP32-S3FH4R2`)**: Peak PSRAM usage across engine rings, service buffers, BLE buffers, and OTA TLS is ~1.5 MB, leaving > 400 KB headroom on the 2 MB PCB part (and > 6.5 MB on the 8 MB devkit).

---

## 3. Fuzzing & Soak Test Coverage

- **Fuzz targets** (`test/fuzz/`):
  - `fuzz_isotp.c` — ISO-TP classic & FD reassembler
  - `fuzz_record.c` — unauthenticated & sealed transport record framing
  - `fuzz_rtn.c` — RTN1 bytecode validator
  - `fuzz_proto.c` — nanopb `HostMsg` / `DeviceMsg` decoder & round-trip encoder
  - `fuzz_rule.c` — MITM `RuleSet` protobuf parser, validator, and bridge matching
- **Deterministic seed corpus**: committed under `test/fuzz/corpus/<target>/` for all five targets so CI (`-DCA_FUZZ=ON`) starts from valid structural seeds plus edge/malformed inputs.
- **Host soak harness** (`test/host/test_soak.c`, registered in CTest):
  - Drives sustained ≥ 80% simulated CAN load on both CAN1 and CAN2 in `PASS_THROUGH` mode with an authenticated streaming client (`frames` + `id_stats`) attached.
  - Default duration: `2 s` simulated time (~2.2 s wall-clock under UBSan) for fast CI execution; configurable via `CA_SOAK_SECONDS=86400` for 24-hour soak runs.
  - Verifies zero crashes, zero authentication/decode failures, zero `frame_ring_dropped`, and bounded stream drop accounting.
