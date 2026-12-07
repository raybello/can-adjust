#!/usr/bin/env python3
"""
can-adjust device CLI (BLE / USB serial / Wi-Fi). Exercises the real pairing and
connection handshakes on hardware before the apps exist.

  tools/.venv/bin/python tools/ca_client.py scan
  tools/.venv/bin/python tools/ca_client.py --ble <addr> pair        # device pairing window must be open
  tools/.venv/bin/python tools/ca_client.py --serial /dev/cu.usbmodem1101 status
  tools/.venv/bin/python tools/ca_client.py --ws ws://ca-1a2b3c.local:8730/v1 monitor
  ... wifi-add <ssid> <psk> | wifi-env (reads CA_WIFI_SSID/CA_WIFI_PASSWORD from .env) | wifi-list | profile <connected|bt-only> | vin | dtc | scan-modules |
      mode <idle|pass|learn|scanner> | sim <scenario> | tool <script> | info | ota <image.bin> <sig.json> | ota-pull <manifest.json|URL> [variant]

The pairing key is stored in ~/.canadjust/<device-id>.json (mode 600).
"""
import argparse
import asyncio
import json
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
from canadjust import canadjust_pb2 as pb  # noqa: E402
from canadjust.client import BleTransport, Client, DeviceError, Pairing, SerialTransport, WsTransport  # noqa: E402

HOME = Path.home() / ".canadjust"


def load_env() -> dict:
    """Read KEY=VALUE pairs from .env in the repo root or the current directory."""
    out = {}
    for f in (Path(__file__).resolve().parents[2] / ".env", Path.cwd() / ".env"):
        if f.exists():
            for line in f.read_text().splitlines():
                line = line.strip()
                if line and not line.startswith("#") and "=" in line:
                    k, v = line.split("=", 1)
                    out[k.strip()] = v.strip().strip('"').strip("'")
    return out


def key_path(device_id: str) -> Path:
    HOME.mkdir(exist_ok=True)
    return HOME / f"{device_id}.json"


async def connect(a):
    if a.ble:
        t = await BleTransport(a.ble).open()
    elif a.serial:
        t = await SerialTransport(a.serial).open()
        if a.verbose:
            t.on_text = lambda line: print(f"  | {line}")
    else:
        t = await WsTransport(a.ws).open()
    return t, Client(t)


async def main(a) -> int:
    if a.cmd == "scan":
        for addr, name, rssi in await BleTransport.scan():
            print(f"{addr}  {name}  {rssi} dBm")
        return 0
    t, c = await connect(a)
    try:
        h = await c.hello()
        print(f"device {h.device_id} fw {h.fw_version} ({h.variant}) paired={h.paired} pairing_open={h.pairing_open} profile={pb.Profile.Name(h.profile)}")
        kp = key_path(h.device_id)
        if a.cmd == "info" and isinstance(t, BleTransport):
            print(await t.info())
            return 0
        if a.cmd == "pair":
            p = await c.pair(a.name)
            p.save(key_path(p.device_id))
            print(f"paired; key stored in {key_path(p.device_id)}")
            await c.auth(p)
            if h.profile == pb.PROFILE_UNSET:
                await c.request("set_profile", pb.SetProfile(profile=pb.PROFILE_CONNECTED if a.connected else pb.PROFILE_BT_ONLY))
                print("profile:", "Connected (Wi-Fi + OTA)" if a.connected else "Bluetooth-only")
            return 0
        if not kp.exists():
            print(f"not paired with {h.device_id}: run 'pair' while the pairing window is open (hold BOOT 3 s)")
            return 2
        await c.auth(Pairing.load(kp))
        args = a.args
        if a.cmd == "status":
            s = (await c.request("get_status")).status_rsp
            print(s)
        elif a.cmd == "wifi-add":
            await c.request("add_wifi", pb.AddWifi(ssid=args[0], psk=args[1] if len(args) > 1 else "", priority=int(args[2]) if len(args) > 2 else 0))
            print("saved (sent encrypted, stored in encrypted NVS)")
        elif a.cmd == "wifi-env":
            # credentials from .env (CA_WIFI_SSID / CA_WIFI_PASSWORD); never printed
            env = load_env()
            ssid, psk = env.get("CA_WIFI_SSID"), env.get("CA_WIFI_PASSWORD", "")
            if not ssid:
                print("CA_WIFI_SSID not set in .env")
                return 2
            await c.request("set_profile", pb.SetProfile(profile=pb.PROFILE_CONNECTED))
            await c.request("add_wifi", pb.AddWifi(ssid=ssid, psk=psk, priority=1))
            print(f"network '{ssid}' saved on the device (password sent encrypted, not shown)")
        elif a.cmd == "ota-pull":
            # ota-pull <manifest.json path or URL> <variant>
            import urllib.request
            src = args[0]
            data = urllib.request.urlopen(src).read() if src.startswith("http") else Path(src).read_bytes()
            v = json.loads(data)["variants"][args[1] if len(args) > 1 else "devkit-sim"]
            await c.request("ota_pull", pb.OtaPull(url=v["url"], size=v["size"], sha256=bytes.fromhex(v["sha256"]), signature=bytes.fromhex(v["signature"]), version=v["version"]))
            print(f"device is downloading {v['version']} from {v['url']}")
        elif a.cmd == "wifi-list":
            for n in (await c.request("list_wifi")).wifi_nets.nets:
                print(f"{n.ssid}  priority {n.priority}")
        elif a.cmd == "wifi-scan":
            for n in (await c.request("scan_wifi", timeout=20)).wifi_nets.nets:
                print(f"{n.rssi:4d} dBm  {'*' if n.secure else ' '} {n.ssid}")
        elif a.cmd == "profile":
            p = pb.PROFILE_CONNECTED if args[0].startswith("c") else pb.PROFILE_BT_ONLY
            await c.request("set_profile", pb.SetProfile(profile=p))
        elif a.cmd == "mode":
            m = {"idle": pb.MODE_IDLE, "pass": pb.MODE_PASS_THROUGH, "learn": pb.MODE_LEARN, "scanner": pb.MODE_SCANNER}[args[0]]
            await c.request("set_mode", pb.SetMode(mode=m))
        elif a.cmd == "vin":
            print((await c.request("read_vin", timeout=15)).vin.vin)
        elif a.cmd == "dtc":
            for d in (await c.request("read_dtc", pb.ReadDtc(), timeout=15)).dtcs.dtcs:
                print(f"{d.text}  ecu 0x{d.ecu:X}")
        elif a.cmd == "scan-modules":
            for m in (await c.request("scan_modules", pb.ScanModules(), timeout=30)).modules.modules:
                print(f"tx 0x{m.tx_id:X} rx 0x{m.rx_id:X}{' (29-bit)' if m.ext else ''}")
        elif a.cmd == "sim":
            print((await c.request("sim_control", pb.SimControl(scenario=args[0] if args else ""))).sim.status)
        elif a.cmd == "tool":
            print((await c.request("sim_control", pb.SimControl(tool_script=args[0]))).sim.status)
        elif a.cmd == "pair-window":
            await c.request("open_pairing", pb.OpenPairing(seconds=int(args[0]) if args else 120))
        elif a.cmd == "monitor":
            await c.request("subscribe", pb.Subscribe(frames=True, id_stats=False, device_log=True))
            t0, n = time.time(), 0
            while time.time() - t0 < (float(args[0]) if args else 10):
                e = await c.events.get()
                k = e.WhichOneof("body")
                if k == "frames":
                    n += e.frames.count
                elif k == "log":
                    print(f"[{e.log.tag}] {e.log.msg}")
                elif k == "status":
                    b = e.status.buses
                    print(f"mode={pb.Mode.Name(e.status.mode)} can1 {b[0].rx_fps}/s load {b[0].load_x10 / 10:.1f}% | can2 {b[1].rx_fps}/s | frames received {n} via {pb.Transport.Name(e.status.transport)}")
        elif a.cmd == "ota":
            img = Path(args[0]).read_bytes()
            meta = json.loads(Path(args[1]).read_text())
            t0 = time.time()
            r = await c.ota_push(img, bytes.fromhex(meta["sha256"]), bytes.fromhex(meta["signature"]), meta["version"],
                                 window=a.window or (1 if a.serial else 4), progress=lambda p: print(f"\r{p}%", end="", flush=True))
            dt = time.time() - t0
            print(f"\n{r.ota.msg}  ({len(img)} bytes in {dt:.1f} s = {len(img) / dt / 1024:.1f} KB/s, window {a.window or (1 if a.serial else 4)})")
        else:
            print(f"unknown command {a.cmd}")
            return 2
        return 0
    except DeviceError as e:
        print(f"device error: {e}")
        return 1
    finally:
        await t.close()


if __name__ == "__main__":
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    g = ap.add_mutually_exclusive_group()
    g.add_argument("--ble", help="BLE address (from 'scan')")
    g.add_argument("--serial", help="USB serial port")
    g.add_argument("--ws", default="ws://127.0.0.1:8730/v1", help="WebSocket URL (default: host simulator)")
    ap.add_argument("--name", default="ca_client.py")
    ap.add_argument("--connected", action="store_true", help="pair: choose the Connected profile (Wi-Fi + OTA) instead of Bluetooth-only")
    ap.add_argument("--window", type=int, default=None,
                    help="ota: chunks in flight (default: 4 on BLE/Wi-Fi, 1 on USB serial, whose driver has no flow control)")
    ap.add_argument("-v", "--verbose", action="store_true")
    ap.add_argument("cmd")
    ap.add_argument("args", nargs="*")
    sys.exit(asyncio.run(main(ap.parse_args())))
