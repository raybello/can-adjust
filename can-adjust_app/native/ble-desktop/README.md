# canadjust-ble (Linux and Windows)

The BLE link for the painted desktop hosts, with the same JSON ops as
`app/modules/apple/Ble.swift` and `app/modules/android/Module.kt`.

- `src/lib.rs`: btleplug (BlueZ on Linux, WinRT on Windows) behind a C ABI
  (`canadjust_ble_call`, `canadjust_ble_free`, `canadjust_ble_set_notify`).
- `shim/lib.rs`: the Exact native-module shim. Exact admits only `exact_js` and
  `std` in a shim; third-party crates come in as a prebuilt library pinned by
  URL and SHA-256 in a package's `exact.json` (`native.library`).

**Status:** compiles (`cargo check`). Not yet attached to the app: a package that
declares `native` fills the app's one native-module slot on every native host,
and its `library` must list every target, so it would replace the Swift module on
macOS/iOS. Attaching it needs (1) per-target `cdylib` builds published as release
assets and (2) the package selected for `linux`/`windows` only. Until then Linux
and Windows connect over Wi-Fi (WebSocket) or USB serial.
