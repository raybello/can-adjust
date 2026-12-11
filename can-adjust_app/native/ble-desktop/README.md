# canadjust-ble (Linux and Windows)

The BLE link for the painted desktop hosts, with the same JSON ops as
`app/modules/apple/Ble.swift` and `app/modules/android/Module.kt`.

## Layout

- `src/lib.rs`: `btleplug` (BlueZ on Linux, WinRT on Windows, CoreBluetooth on macOS for local testing) behind a C ABI:
  - `canadjust_ble_abi_version() -> u32` (returns `1`)
  - `canadjust_ble_call(json_in) -> json_out` (returns `{"ok": ...}` or `{"error": "..."}`, free with `canadjust_ble_free`)
  - `canadjust_ble_free(ptr)` (null-safe)
  - `canadjust_ble_set_notify(cb)` (nullable C callback announcing `"ble.scan"` / `"ble.link"`)
- `shim/lib.rs`: the Exact native-module shim (`CanAdjustBle`). Exact admits only `exact_js` and `std` in a shim; third-party crates come in as a prebuilt dynamic library (`cdylib`) pinned by URL and SHA-256 in `exact.json` (`native.library`).
- `exact.json` & `package.json`: Exact native package template (`@canadjust/ble-desktop`) referencing `shim/lib.rs` and `link: "canadjust_ble"`.
- `scripts/build-prebuilt.sh` & `scripts/build-prebuilt.ps1`: compile the release `cdylib` with the target's `SONAME` / `install_name` and emit the Exact prebuilt package layout under `dist/`.

## Building & Packaging

Requires Rust 1.77+ (`rust-version = "1.77"`).

### Host build (Linux / macOS)

```bash
cd can-adjust_app/native/ble-desktop
cargo test
./scripts/build-prebuilt.sh
```

### Host build (Windows PowerShell)

```powershell
cd can-adjust_app\native\ble-desktop
cargo test
.\scripts\build-prebuilt.ps1
```

Both scripts produce:

```text
dist/
├── libraries/<target>/
│   └── libcanadjust_ble.so | canadjust_ble.dll (+ .dll.lib) | libcanadjust_ble.dylib
└── package/
    ├── exact.json       # native.library.<target> pinned to {url, sha256}
    ├── manifest.json    # build metadata (abiVersion, target, size, sha256)
    ├── package.json
    └── shim/lib.rs
```

Pass `--url-base https://github.com/raybello/can-adjust/releases/download/<tag>` (or `-UrlBase` on Windows) when publishing release assets so `dist/package/exact.json` records `https:` URLs instead of local `file:` URLs.

## Cross-Build Targets (Linux & Windows)

Exact's `package-libraries.mjs` fetches the prebuilt library keyed by Rust target triple and verifies its SHA-256 before Cargo links the shim:

| Platform | Rust Target Triple | Artifact | Linker Flag / Notes |
|---|---|---|---|
| Linux x86_64 | `x86_64-unknown-linux-gnu` | `libcanadjust_ble.so` | `-Wl,-soname,libcanadjust_ble.so`; needs `libdbus-1-dev` (BlueZ D-Bus) |
| Linux ARM64 | `aarch64-unknown-linux-gnu` | `libcanadjust_ble.so` | `-Wl,-soname,libcanadjust_ble.so`; build on ARM64 runner or with `cross` + `libdbus-1-dev:arm64` |
| Windows x86_64 | `x86_64-pc-windows-msvc` | `canadjust_ble.dll` | Build on Windows MSVC runner (`btleplug` uses WinRT Bluetooth APIs) |
| Windows ARM64 | `aarch64-pc-windows-msvc` | `canadjust_ble.dll` | Build on Windows MSVC runner with `aarch64-pc-windows-msvc` target |

Example release matrix commands:

```bash
# On ubuntu-latest (x86_64)
sudo apt-get install -y libdbus-1-dev pkg-config
./scripts/build-prebuilt.sh --target x86_64-unknown-linux-gnu --url-base "$RELEASE_URL"

# On ubuntu-24.04-arm (aarch64)
sudo apt-get install -y libdbus-1-dev pkg-config
./scripts/build-prebuilt.sh --target aarch64-unknown-linux-gnu --url-base "$RELEASE_URL"
```

```powershell
# On windows-latest (x86_64)
.\scripts\build-prebuilt.ps1 -Target x86_64-pc-windows-msvc -UrlBase $env:RELEASE_URL
```

## Attaching to `can-adjust_app/app`

Exact's native-module slot is filled by a single direct dependency whose `exact.json` declares `native`. Because `app/modules/apple/Ble.swift` handles CoreBluetooth on macOS/iOS, attach `@canadjust/ble-desktop` only for Linux/Windows desktop builds (or after publishing per-target release assets and merging the `native.library` map across all desktop targets). Until release assets are published, Linux and Windows connect over Wi-Fi (WebSocket) or USB serial.
