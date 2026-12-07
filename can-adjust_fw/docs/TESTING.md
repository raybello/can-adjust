# Testing

| Layer | Where | Run |
|---|---|---|
| Emulator conformance + driver ↔ emulator (19) | `test/host/test_mcp2518fd.c` | `ctest --test-dir build-host -R mcp` |
| ISO-TP (classic, FD, escape lengths, BS/STmin, timeouts, WAIT, overflow), parsers, RTN1 validation (28) | `test/host/test_isotp.c` | |
| Simulated vehicle ↔ simulated tool (8) | `test/host/test_sim.c` | |
| Engine integration: auto-baud, bridge + latency, rules (incl. ISO-TP aware), scanner, PID polling, learn ring, routine VM (prompts, preconditions, VIN check, 0x27 stop, abort cleanup), bus-off, **TS-compiled fixture** (20) | `test/host/test_engine.c` | |
| Crypto vs RFC 7748 / 5869 / 4231, pairing, sealing, replay, tamper (5) | `test/host/test_secure.c` | |
| Protocol end-to-end in process: pairing window, auth, streams, scanner, rules persistence, routine store/run, OTA signature, profile + Wi-Fi, sim control + learn (13) | `test/host/test_service.c` | |
| Fuzzing: RTN1 validator, ISO-TP receiver, unauthenticated records | `test/fuzz/` | Linux + clang: `-DCA_FUZZ=ON` |
| TypeScript unit: framing, crypto, OBD, analyzer/compiler, packages, catalog (12) | `can-adjust_app/packages/core/test/unit.test.ts` | `bun test` |
| TypeScript ↔ simulator over WebSocket: pairing, reconnect, streams, scanner, **learn → compile → replay**, 0x27 gate, rules, auto-baud, Wi-Fi, OTA (18) | `…/test/e2e.test.ts` | `bun test` (needs `build-host/can-adjust-sim`) |
| On target (dev kit): console, serial pairing, scanner + streaming, bridge latency, BLE pairing | `test/target/test_devkit.py` | `CA_PORT=/dev/cu.usbmodemXXXX pytest test/target` |

All host tests use a **virtual clock** (deterministic); the simulator executable
uses the real clock. CI (`.github/workflows/`) runs host tests with ASan+UBSan,
the fuzzers, generated-code checks, the three ESP-IDF builds with a 95 %
image-size gate, the TypeScript suites against a freshly built simulator, and
catalog validation.

## Fixtures

`test/fixtures/brake_bleed.rtn` / `.steps.json` are produced by the TypeScript
compiler from a real learn session in the simulator
(`UPDATE_FIXTURES=1 bun test` in `can-adjust_app/packages/core`) and executed
by the C engine test — the cross-language contract for RTN1.

## Soak

`./build-host/can-adjust-sim --scenario drive_cycle` with
`tools/ca_client.py monitor 86400` (host) or the dev kit with `--serial`
(device) for 24 h; watch heap/PSRAM in `status` and dropped-frame counters.
