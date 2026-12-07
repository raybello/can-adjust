# Device ↔ app protocol (v1)

Schema: [`proto/canadjust.proto`](../proto/canadjust.proto). Implementations:
C (`components/ca_core/src/service.c`, `secure.c`), TypeScript
(`can-adjust_app/packages/core/src/client.ts`, `session.ts`), Python
(`tools/canadjust/client.py`). All three are tested against each other.

## Records

Every message is one **record**:

| Kind | Bytes |
|---|---|
| plain | `0x01` · protobuf (`HostMsg` app→device, `DeviceMsg` device→app) |
| sealed | `0x02` · `ctr` u64 LE · AES-128-GCM(protobuf) · tag[16] |

Plain records are accepted only for `Hello`, `PairStart`, `AuthBegin`,
`AuthProof` and their responses; anything else before authentication gets
`ERR_AUTH`. Sealed record nonce = `00 00 00 dir` · `ctr` (u64 LE), `dir` = 1 app→device,
2 device→app; AAD = the 9-byte header; counters must strictly increase
(replays are dropped silently).

## Transports

| Transport | Framing | Notes |
|---|---|---|
| BLE | u16 LE length + record, split into MTU-3 chunks over the GATT byte stream | service `5CA1AB1E-CA0D-4D57-9A4E-000000000000`; RX `…0001` write/write-no-rsp; TX `…0002` notify; INFO `…0003` read (`id=..;fw=..;proto=1;profile=..;ip=..;port=..`) |
| Wi-Fi | one binary WebSocket message per record | `ws://<device-id>.local:8730/v1`, mDNS `_canadjust._tcp` |
| USB serial | `0x00` · COBS(record · crc16-CCITT BE) · `0x00` | shares the console; text lines never contain 0x00 |

The device never sends half a record on BLE: when the stack is short of
buffers the record is dropped and counted (`FrameBatch.dropped`).

## Pairing and authentication

```
pairing window open?  (first boot until first pairing · BOOT held 3 s · authenticated OpenPairing)
app    → PairStart{client_id[16], client_pub[32] X25519, client_name}
device → PairRsp{device_pub[32], device_id, confirm[16]}
         z   = X25519(priv, peer_pub)
         ltk = HKDF-SHA256(salt="canadjust-pair-v1", ikm=z, info=client_id|client_pub|device_pub, 32)
         confirm = HMAC-SHA256(ltk,"confirm")[0..16)   (app aborts on mismatch)

every connection:
app    → AuthBegin{client_id, cn[16]}          device → AuthChallenge{dn[16]}
app    → AuthProof{HMAC(ltk,"auth-c"|cn|dn)}   device → AuthOk{HMAC(ltk,"auth-d"|cn|dn)}
okm = HKDF-SHA256(salt=cn|dn, ikm=ltk, info="canadjust-session-v1", 32)
k_app→dev = okm[0..16), k_dev→app = okm[16..32)
```

The device keeps up to 8 clients (oldest evicted). Keys are stored in encrypted
NVS on the device and in the platform keychain in the apps. BLE link-layer
bonding (LE Secure Connections, Just Works) is accepted but not required.
"Simple security" trade-off: a man-in-the-middle present *during* the pairing
window could pair; the window is short and requires physical access.

Wi-Fi credentials (`AddWifi`) are only ever sent inside a sealed session and
are stored in the `wifi_cred` NVS namespace (encrypted). `ListWifi` never
returns passphrases.

## Requests → responses

`HostMsg.id` is echoed in `Response.id`; `Response.status` is `OK` or an
`ERR_*` with a human-readable `error`. Diagnostic requests are asynchronous on
the device but still produce exactly one response.

| Area | Requests |
|---|---|
| session | `hello` `pair_start` `auth_begin` `auth_proof` |
| system | `get_status` `set_time` `reboot` `factory_reset` `open_pairing` `list_clients` `revoke_client` |
| connectivity | `set_profile` `scan_wifi` `add_wifi` `forget_wifi` `list_wifi` |
| CAN | `get_bus_config` `set_bus_config` `auto_baud` `set_mode` `get_rules` `set_rules` `subscribe` |
| diagnostics | `raw_request` `scan_modules` `read_vin` `read_readiness` `read_dtc` `clear_dtc` `poll_pids` |
| routines | `list_vehicles` `list_routines` `put_routine` `get_routine` `delete_routine` `run_routine` `routine_input` `abort_routine` `learn_fetch` |
| OTA | `ota_begin` `ota_chunk` `ota_end` `ota_pull` |
| simulator | `sim_control` (scenario, fault injection, scan-tool scripts; sim builds only) |

## Events

`frames` (FrameBatch), `id_stats` (heat map deltas), `log`, `mode`, `bus`
(`tool_detected`, `tool_gone`, `bus_off`, `recovered`, `rate_mismatch`),
`signals` (PID polling), `routine` (state, progress, prompt + choices, result),
`auto_baud`, `ota`, `status` (1 Hz while streaming).

`FrameBatch.records`: `flags u8 · bus u8 · id u32 LE · len u8 · ts_offset u24 LE · data[len]`
relative to `base_ts_us`. Flags: EXT 0x01, RTR 0x02, FDF 0x04, BRS 0x08,
ESI 0x10, TX 0x20 (sent by the device), BLOCKED 0x40 (dropped by a rule).

## Connectivity profile

Chosen at first pairing: **Connected** (Wi-Fi allowed, OTA push or device
pull from the release URL) or **Bluetooth-only** (Wi-Fi radio never started,
OTA pushed by the app over BLE). With configured networks the device joins
the highest-priority visible one and retries with backoff (30 s → 10 min);
BLE stays available throughout.

## OTA

`ota_begin{size, sha256, signature(DER ECDSA P-256 over SHA-256), version}`,
`ota_chunk{offset, data}` sequentially, `ota_end` → the device recomputes
SHA-256, verifies the signature against the compiled-in key, activates the
image and reboots. The new image must pass its self-test or the bootloader
rolls back. Release images and `manifest.json` come from GitHub Releases
(`.github/workflows/fw-release.yml`, `tools/sign_firmware.py`).
