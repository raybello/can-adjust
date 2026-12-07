"""
can-adjust reference client (Python): BLE (bleak), USB serial (pyserial) and
Wi-Fi WebSocket (websockets) transports + the pairing/auth/sealing scheme of
components/ca_core/src/secure.c. Used for on-target testing of the device
firmware before the apps exist, and by test/target/.
"""
from __future__ import annotations

import asyncio
import json
import os
import struct
from dataclasses import dataclass
from pathlib import Path
from typing import Callable

from cryptography.hazmat.primitives import hashes, hmac
from cryptography.hazmat.primitives.asymmetric.x25519 import X25519PrivateKey, X25519PublicKey
from cryptography.hazmat.primitives.ciphers.aead import AESGCM
from cryptography.hazmat.primitives.kdf.hkdf import HKDF
from cryptography.hazmat.primitives.serialization import Encoding, PublicFormat

from . import canadjust_pb2 as pb

SERVICE_UUID = "5ca1ab1e-ca0d-4d57-9a4e-000000000000"
RX_UUID = "5ca1ab1e-ca0d-4d57-9a4e-000000000001"
TX_UUID = "5ca1ab1e-ca0d-4d57-9a4e-000000000002"
INFO_UUID = "5ca1ab1e-ca0d-4d57-9a4e-000000000003"
PLAIN, SEALED = 0x01, 0x02


# ----------------------------------------------------------------- crypto
def _hmac(key: bytes, msg: bytes) -> bytes:
    h = hmac.HMAC(key, hashes.SHA256())
    h.update(msg)
    return h.finalize()


def _hkdf(salt: bytes, ikm: bytes, info: bytes, n: int = 32) -> bytes:
    return HKDF(algorithm=hashes.SHA256(), length=n, salt=salt, info=info).derive(ikm)


@dataclass
class Pairing:
    client_id: bytes
    ltk: bytes
    device_id: str

    def save(self, path: Path) -> None:
        path.write_text(json.dumps({"client_id": self.client_id.hex(), "ltk": self.ltk.hex(), "device_id": self.device_id}))
        os.chmod(path, 0o600)

    @staticmethod
    def load(path: Path) -> "Pairing":
        d = json.loads(path.read_text())
        return Pairing(bytes.fromhex(d["client_id"]), bytes.fromhex(d["ltk"]), d["device_id"])


class Session:
    def __init__(self, k_tx: bytes, k_rx: bytes):
        self.tx, self.rx = AESGCM(k_tx), AESGCM(k_rx)
        self.tx_ctr = 0
        self.rx_ctr = 0

    @staticmethod
    def _nonce(direction: int, ctr: int) -> bytes:
        return bytes([0, 0, 0, direction]) + struct.pack("<Q", ctr)

    def seal(self, pt: bytes) -> bytes:
        self.tx_ctr += 1
        hdr = bytes([SEALED]) + struct.pack("<Q", self.tx_ctr)
        return hdr + self.tx.encrypt(self._nonce(1, self.tx_ctr), pt, hdr)

    def open(self, rec: bytes) -> bytes:
        ctr = struct.unpack_from("<Q", rec, 1)[0]
        if ctr <= self.rx_ctr:
            raise ValueError("replayed record")
        pt = self.rx.decrypt(self._nonce(2, ctr), rec[9:], rec[:9])
        self.rx_ctr = ctr
        return pt


# ----------------------------------------------------------------- framing
def crc16_ccitt(d: bytes, crc: int = 0xFFFF) -> int:
    for x in d:
        crc ^= x << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) & 0xFFFF if crc & 0x8000 else (crc << 1) & 0xFFFF
    return crc


def cobs_encode(data: bytes) -> bytes:
    out, idx, code = bytearray([0]), 0, 1
    for b in data:
        if b == 0:
            out[idx] = code
            idx, code = len(out), 1
            out.append(0)
        else:
            out.append(b)
            code += 1
            if code == 0xFF:
                out[idx] = code
                idx, code = len(out), 1
                out.append(0)
    out[idx] = code
    return bytes(out)


def cobs_decode(data: bytes) -> bytes:
    out, i = bytearray(), 0
    while i < len(data):
        code = data[i]
        i += 1
        out += data[i : i + code - 1]
        i += code - 1
        if code != 0xFF and i < len(data):
            out.append(0)
    return bytes(out)


# ----------------------------------------------------------------- transports
class Transport:
    on_record: Callable[[bytes], None] = lambda self, r: None
    on_text: Callable[[str], None] = lambda self, t: None

    async def send(self, rec: bytes) -> None: ...
    async def close(self) -> None: ...


class WsTransport(Transport):
    def __init__(self, url: str):
        self.url = url

    async def open(self):
        import websockets

        self.ws = await websockets.connect(self.url, max_size=None)
        self.task = asyncio.create_task(self._rx())
        return self

    async def _rx(self):
        async for m in self.ws:
            self.on_record(m)

    async def send(self, rec: bytes) -> None:
        await self.ws.send(rec)

    async def close(self) -> None:
        await self.ws.close()


class SerialTransport(Transport):
    def __init__(self, port: str, baud: int = 115200):
        self.port, self.baud = port, baud

    async def open(self):
        import serial

        self.ser = serial.Serial(self.port, self.baud, timeout=0.02)
        self.task = asyncio.create_task(self._rx())
        return self

    async def _rx(self):
        in_frame, frame, line = False, bytearray(), bytearray()
        while True:
            data = await asyncio.to_thread(self.ser.read, 512)
            for b in data:
                if b == 0:
                    if in_frame and frame:
                        d = cobs_decode(bytes(frame))
                        if len(d) > 2 and crc16_ccitt(d[:-2]) == (d[-2] << 8 | d[-1]):
                            self.on_record(d[:-2])
                        in_frame = False
                    else:
                        in_frame = True
                    frame = bytearray()
                elif in_frame:
                    frame.append(b)
                elif b == 10:
                    self.on_text(line.decode(errors="replace"))
                    line = bytearray()
                elif b != 13:
                    line.append(b)

    async def send(self, rec: bytes) -> None:
        body = rec + struct.pack(">H", crc16_ccitt(rec))
        self.ser.write(b"\x00" + cobs_encode(body) + b"\x00")

    async def console(self, line: str) -> None:
        self.ser.write(line.encode() + b"\n")

    async def close(self) -> None:
        self.task.cancel()
        self.ser.close()


class BleTransport(Transport):
    def __init__(self, address: str):
        self.address = address
        self.buf = bytearray()

    @staticmethod
    async def scan(timeout: float = 5.0):
        from bleak import BleakScanner

        found = await BleakScanner.discover(timeout=timeout, service_uuids=[SERVICE_UUID], return_adv=True)
        return [(d.address, a.local_name or d.name, a.rssi) for d, a in found.values()]

    async def open(self):
        from bleak import BleakClient

        self.cli = BleakClient(self.address)
        await self.cli.connect()
        self.mtu = max(23, self.cli.mtu_size)
        await self.cli.start_notify(TX_UUID, self._notify)
        return self

    def _notify(self, _h, data: bytearray):
        self.buf += data
        while len(self.buf) >= 2:
            n = self.buf[0] | self.buf[1] << 8
            if len(self.buf) < n + 2:
                break
            rec = bytes(self.buf[2 : 2 + n])
            del self.buf[: 2 + n]
            self.on_record(rec)

    async def info(self) -> str:
        return (await self.cli.read_gatt_char(INFO_UUID)).decode()

    async def send(self, rec: bytes) -> None:
        # one record at a time: concurrent requests must not interleave their GATT writes
        if not hasattr(self, "_tx_lock"):
            self._tx_lock = asyncio.Lock()
        stream = struct.pack("<H", len(rec)) + rec
        chunk = self.mtu - 3
        async with self._tx_lock:
            for i in range(0, len(stream), chunk):
                await self._wait_ready()
                await self.cli.write_gatt_char(RX_UUID, stream[i : i + chunk], response=False)

    async def _wait_ready(self) -> None:
        # CoreBluetooth silently DROPS write-without-response packets queued while
        # canSendWriteWithoutResponse is false, and bleak does not check it. One lost
        # fragment desynchronises the length-prefixed stream, so wait for readiness.
        p = getattr(getattr(self.cli, "_backend", None), "_peripheral", None)
        if p is None or not hasattr(p, "canSendWriteWithoutResponse"):
            return
        for _ in range(2000):
            if p.canSendWriteWithoutResponse():
                return
            await asyncio.sleep(0.002)

    async def close(self) -> None:
        await self.cli.disconnect()


# ----------------------------------------------------------------- client
class DeviceError(Exception):
    def __init__(self, status: int, msg: str):
        super().__init__(f"{pb.Status.Name(status)}: {msg}")
        self.status = status


class Client:
    PLAIN_OK = {"hello", "pair_start", "auth_begin", "auth_proof"}

    def __init__(self, t: Transport):
        self.t = t
        t.on_record = self._on_record
        self.session: Session | None = None
        self.next_id = 1
        self.pending: dict[int, asyncio.Future] = {}
        self.events: asyncio.Queue = asyncio.Queue()

    def _on_record(self, rec: bytes) -> None:
        try:
            pbytes = rec[1:] if rec[0] == PLAIN else self.session.open(rec)  # type: ignore[union-attr]
        except Exception:
            return
        m = pb.DeviceMsg.FromString(pbytes)
        if m.WhichOneof("m") == "rsp":
            f = self.pending.pop(m.rsp.id, None)
            if f and not f.done():
                f.set_result(m.rsp)
        else:
            self.events.put_nowait(m.evt)

    async def request(self, field: str, msg=None, timeout: float = 10.0, check: bool = True) -> pb.Response:
        hm = pb.HostMsg(id=self.next_id)
        self.next_id += 1
        getattr(hm, field).CopyFrom(msg if msg is not None else pb.Empty())
        raw = hm.SerializeToString()
        rec = bytes([PLAIN]) + raw if (field in self.PLAIN_OK or not self.session) else self.session.seal(raw)
        fut = asyncio.get_running_loop().create_future()
        self.pending[hm.id] = fut
        await self.t.send(rec)
        rsp = await asyncio.wait_for(fut, timeout)
        if check and rsp.status != pb.OK:
            raise DeviceError(rsp.status, rsp.error)
        return rsp

    async def ota_push(self, img: bytes, sha256: bytes, signature: bytes, version: str, chunk: int = 1800, window: int = 3, progress=None) -> pb.Response:
        """Stream an image with up to `window` chunks in flight (the device processes them in
        order; the first error fails the upload). window=1 is the old stop-and-wait."""
        begin = pb.OtaBegin(size=len(img), sha256=sha256, signature=signature, version=version)
        for attempt in range(3):  # a link that just (re)connected can miss the first request
            try:
                await self.request("ota_begin", begin, timeout=15)
                break
            except asyncio.TimeoutError:
                if attempt == 2:
                    raise
        inflight: list[asyncio.Task] = []
        done = 0
        for off in range(0, len(img), chunk):
            inflight.append(asyncio.create_task(self.request("ota_chunk", pb.OtaChunk(offset=off, data=img[off : off + chunk]), timeout=60)))
            await asyncio.sleep(0)  # let the task send in order
            if len(inflight) >= window:
                await inflight.pop(0)
                done += 1
                if progress:
                    progress(min(100, done * chunk * 100 // len(img)))
        for t in inflight:
            await t
        if progress:
            progress(100)
        return await self.request("ota_end", timeout=60)

    async def hello(self) -> pb.HelloRsp:
        return (await self.request("hello", pb.Hello(protocol_version=1, client_name="ca-client.py"))).hello

    async def pair(self, name: str) -> Pairing:
        cid = os.urandom(16)
        priv = X25519PrivateKey.generate()
        pub = priv.public_key().public_bytes(Encoding.Raw, PublicFormat.Raw)
        r = (await self.request("pair_start", pb.PairStart(client_id=cid, client_pub=pub, client_name=name))).pair
        z = priv.exchange(X25519PublicKey.from_public_bytes(r.device_pub))
        ltk = _hkdf(b"canadjust-pair-v1", z, cid + pub + r.device_pub)
        if _hmac(ltk, b"confirm")[:16] != r.confirm:
            raise RuntimeError("pairing confirmation mismatch")
        return Pairing(cid, ltk, r.device_id)

    async def auth(self, p: Pairing) -> None:
        cn = os.urandom(16)
        dn = (await self.request("auth_begin", pb.AuthBegin(client_id=p.client_id, client_nonce=cn))).auth_challenge.device_nonce
        ok = (await self.request("auth_proof", pb.AuthProof(mac=_hmac(p.ltk, b"auth-c" + cn + dn)))).auth_ok.mac
        if _hmac(p.ltk, b"auth-d" + cn + dn) != ok:
            raise RuntimeError("device failed authentication")
        okm = _hkdf(cn + dn, p.ltk, b"canadjust-session-v1")
        self.session = Session(okm[:16], okm[16:])
