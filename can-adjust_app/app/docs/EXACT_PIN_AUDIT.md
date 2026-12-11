# Expo Exact Pin & Risk R1 Audit (`CADJ-51`)

## Current Pin
- **Pinned commit:** `7fda4e5a750ffbb2923437c8bae5670cbfdffac2` (`can-adjust_app/app/EXACT_COMMIT`)
- **M2.0 Go/No-Go Gate:** **GO** (verified 2026-12-07; re-verified during M2.10 rollout 2026-12-11)

## Mitigations Enforced in CI
1. **Exact commit pinned to a full 40-char SHA** (`can-adjust_app/app/EXACT_COMMIT`) and validated on every PR by `can-adjust_app/tools/check-exact-boundary.ts`.
2. **Framework-free `@canadjust/core`:** all protocol, AES-GCM session crypto, transport framing, OBD-II/UDS decoders, DBC signals, DTC database, and RTN1 routine compiler/package logic live in `packages/core/src/` with zero `@exact/*`, React, or `app/` imports — enforced automatically in CI.
3. **Native platform risks resolved in M2.10:**
   - **macOS XProtect (`CADJ-58`):** Resolved via ad-hoc signing (`EXACT_IDENTITY=-`) and `tools/mac-run.sh`; 6/6 native macOS contract tests pass (`PR #8`).
   - **Linux & Windows prebuilt BLE shims (`CADJ-61`):** Resolved via `native/ble-desktop` prebuilt packaging (`build-prebuilt.sh`/`.ps1`) and multi-OS CI (`.github/workflows/ble-desktop.yml`) verifying `libcanadjust_ble.so` & `canadjust_ble.dll` + live Bun FFI `dlopen` on `ubuntu-24.04` and `windows-2022` (`PR #3`, `PR #10`).
   - **Native socket 256-op cap:** Mitigated by queuing records through `QueuedTransport` / `Conn.flush` and pacing OTA push chunks from the 100 ms pump in `app/src/hub.ts` & `connect.ts`.

## Safe Exact Pin Upgrade Checklist
Before bumping `EXACT_COMMIT`:
1. Update `can-adjust_app/app/EXACT_COMMIT` to the new 40-char SHA and run `bun exact.mjs update`.
2. Run `bun tools/check-exact-boundary.ts` and `cd packages/core && bun test && bun run typecheck`.
3. Run `bun exact.mjs contract build app.contract --json --errors-only` (must output `[]`).
4. Run `bun exact.mjs test web` and `./tools/mac-run.sh --test` against `tools/sim.sh` (all 6 tests must pass on both).
5. Re-verify `ble-desktop` CI on `ubuntu-24.04` and `windows-2022`.
