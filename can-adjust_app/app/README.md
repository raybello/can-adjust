# can-adjust app (Expo Exact)

One source for macOS, iOS, Android, Windows, Linux and the web, built with
[Expo Exact](https://github.com/expo/exact) at the commit in [`EXACT_COMMIT`](EXACT_COMMIT).
All device logic is [`@canadjust/core`](../packages/core), mounted into the
data module as `./core` (`app.json` → `typescript.sources`).

```
app.contract          the shell: rail, top bar (device selector, streaming switch), inspector, developer log, status bar
screens/*.contract    one file per screen (connect, dashboard, live, trace, graphs, logs, scanner, functions, learn, rules, device)
shapes.contract       shapes shared by the shell and the screens
parts.contract        Card, KvRow, Chip, Heading, Empty
app.forma             theme tokens (dark developer-tool palette; light values included)
app.ts                grants + the source table, composed from src/*.ts
src/hub.ts            one connection over any transport, pairing/auth, events → live model, the 10 Hz snapshot
src/connect.ts        WebSocket stream, BLE native module, USB serial, discovery, pairing, Wi-Fi setup
src/surfaces.ts       Canvas 2D: heat map, bit flips, plots, widgets (drawn from the live model every frame)
src/*.ts              one file per feature (dashboard, live, trace, scanner, routines, device, recorder, signalstore)
modules/apple/Ble.swift      CoreBluetooth (iOS + macOS)
modules/android/Module.kt    Android BLE
../native/ble-desktop        btleplug (Linux + Windows) — not yet attached, see its README
app.test.contract     contract tests (web, against the simulator)
tools/sim.sh          the host simulator for tests (fresh data, pairing window kept open)
```

## How data flows

Exact data modules have no ambient callbacks: a WebSocket's messages arrive in a
stream resource's mapper, BLE notifications in a native-module read, serial bytes
in `serialInput`. Each pushes raw bytes into a `QueuedTransport` (core). The shell's
`liveState` resource is asked every 100 ms; it **pumps** the transport into the
`DeviceClient` (delivering responses, which resolves requests awaited by other
answers, and events, which update the `LiveModel`) and returns the `Live` snapshot.
Per-frame data never crosses into Contract: the heat map, graphs and widgets are
Canvas surfaces that `draw()` from the live model at display rate (plan §5.4).

Measured in the M2.0 spike (web host, simulator): the full simulated bus
(~1,400 frames/s) plus a synthetic 2,400 frames/s through AES-GCM open + decode +
model update, ~3,750 frames/s total with the pump under 1 ms per tick and no drops;
the heat map draws 300–400 IDs in under 1 ms per frame.

## Run it

Prerequisites: an Exact checkout at `EXACT_COMMIT` (`git clone https://github.com/expo/exact ~/Github/exact && git -C ~/Github/exact checkout $(cat EXACT_COMMIT)`),
`bun ~/Github/exact/scripts/exact.mjs setup`, Bun 1.4.2. Apple builds need Xcode 27.1 or later.

```bash
cd can-adjust_app/app
EXACT=~/Github/exact bun exact.mjs --help      # once: links .exact/checkout
cd .. && bun install && cd app
tools/sim.sh &                                  # simulator at ws://127.0.0.1:8730/v1
bun exact.mjs web                               # http://127.0.0.1:8765/ → Connect → "Simulator on this computer" → Pair
bun exact.mjs test web                          # contract tests (needs tools/sim.sh)
bun exact.mjs test macos                        # the same tests on the native macOS host
bun exact.mjs mac --run                         # macOS
DEVELOPMENT_TEAM=<team> bun exact.mjs ios --device --run   # iPhone
```

**Signing & XProtect (macOS).** A revoked Apple Development certificate in the keychain makes the macOS
app fail to launch (`spctl`: `CSSMERR_TP_CERT_REVOKED`), and unsigned/quarantined artifacts can be
blocked by XProtect. Use `tools/mac-run.sh` (which defaults to `EXACT_IDENTITY=-` ad-hoc signing and
clears quarantine xattrs) for local runs and native tests:

```bash
./tools/mac-run.sh --test             # starts tools/sim.sh and runs all 6 native macOS contract tests
./tools/mac-run.sh --run              # builds and launches can-adjust.app natively
./tools/mac-run.sh --run --real-ble   # enables real CoreBluetooth radio
```

An iPhone build needs development profiles
for `io.github.raybello.canadjust` and, for `test ios --device`, Exact's runner
`com.exact.touches.xctrunner`: let Xcode create them (any project with that bundle ID,
automatic signing, your team, run once on the phone), then trust the certificate on the
phone (Settings → General → VPN & Device Management).

**iPhone tests.** `tools/device.test.contract` is the phone's suite (tabs and More instead
of the rail). The phone reaches the simulator over the LAN: run `tools/sim.sh` on the Mac,
set the address in that file to the Mac's (`ipconfig getifaddr en0`), allow the simulator
and `bun` through the macOS firewall, keep the phone unlocked on the same Wi-Fi, and allow
Local Network on the phone for both ExactTouches-Runner and can-adjust.

```bash
DEVELOPMENT_TEAM=<team> bun exact.mjs ios --device
DEVELOPMENT_TEAM=<team> bun exact.mjs test ios --device tools/device.test.contract
```

**Native hosts and sockets.** On macOS and iOS, `socket.send` is allowed only in a
mutation's synchronous part, the socket's own mapper, or an answer in flight; a request
sent after an `await` throws there (the web allows it anywhere). `wsLink` sends at once
where allowed and otherwise queues the record for the pump (`Conn.flush`).

`CANADJUST_REAL_BLE=1` at build time lets the BLE module use the real radio under
Exact's test driver (hardware-in-the-loop); without it the driver sees an adapter that is off.

## Platforms

| Platform | Links | Notes |
|---|---|---|
| Web | Wi-Fi (WebSocket), USB (Web Serial, Chromium) | no Bluetooth; GitHub release downloads blocked by CORS, so OTA there is device pull |
| macOS | BLE, Wi-Fi, USB | needs Local Network permission for Wi-Fi |
| iOS | BLE, Wi-Fi | no USB serial on iOS |
| Android | BLE, Wi-Fi, USB | Kotlin module written, not yet built here |
| Linux / Windows | Wi-Fi, USB | BLE library written, not yet attached (`native/ble-desktop`) |
