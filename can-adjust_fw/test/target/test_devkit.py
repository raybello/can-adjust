"""
On-target tests for the devkit-sim firmware (Freenove ESP32-S3-WROOM, N8R8).

    idf.py -B build-devkit -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.devkit-sim" build
    idf.py -B build-devkit -p /dev/cu.usbmodemXXXX flash
    tools/.venv/bin/pip install pytest pytest-asyncio
    CA_PORT=/dev/cu.usbmodemXXXX tools/.venv/bin/pytest test/target -v
    # BLE tests (macOS/Linux with Bluetooth):
    CA_PORT=... CA_BLE=1 tools/.venv/bin/pytest test/target -v

The serial link pairs only while the pairing window is open (first boot, or
'pair' console command / BOOT held 3 s). The tests open it over the console.
NOTE: first boot burns eFuse BLOCK_KEY5 for NVS encryption (irreversible, harmless).
"""
import asyncio
import os
import sys
import time
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
from canadjust import canadjust_pb2 as pb  # noqa: E402
from canadjust.client import BleTransport, Client, SerialTransport  # noqa: E402

PORT = os.environ.get("CA_PORT")
pytestmark = pytest.mark.skipif(not PORT, reason="set CA_PORT to the board's USB serial port")


@pytest.fixture
async def serial_client():
    t = await SerialTransport(PORT).open()
    lines = []
    t.on_text = lines.append
    c = Client(t)
    c.lines = lines
    yield t, c
    await t.close()


async def pair_over_serial(t, c):
    await t.console("pair 60")
    await asyncio.sleep(0.3)
    p = await c.pair("pytest-target")
    await c.auth(p)
    return p


async def test_console_status(serial_client):
    t, c = serial_client
    await t.console("status")
    await asyncio.sleep(1.0)
    assert any("mode=" in line for line in c.lines), c.lines[-10:]


async def test_pair_auth_status_over_serial(serial_client):
    t, c = serial_client
    h = await c.hello()
    assert h.variant == "devkit-sim" and h.sim
    await pair_over_serial(t, c)
    s = (await c.request("get_status")).status_rsp
    assert len(s.buses) == 2 and s.buses[0].up and s.buses[1].up
    assert s.buses[0].rx_fps > 500, "simulated vehicle traffic should flow through the emulated MCP2518FD"


async def test_scanner_and_stream_on_target(serial_client):
    t, c = serial_client
    await pair_over_serial(t, c)
    assert (await c.request("read_vin", timeout=15)).vin.vin == "1HGCM82633ASIM001"
    await c.request("subscribe", pb.Subscribe(frames=True))
    n, t0 = 0, time.time()
    while time.time() - t0 < 3:
        e = await asyncio.wait_for(c.events.get(), 5)
        if e.WhichOneof("body") == "frames":
            n += e.frames.count
    await c.request("subscribe", pb.Subscribe())
    assert n > 500, f"only {n} frames in 3 s over USB serial"


async def test_bridge_latency_and_learn(serial_client):
    t, c = serial_client
    await pair_over_serial(t, c)
    await c.request("sim_control", pb.SimControl(scenario="tool_idle"))
    await c.request("set_mode", pb.SetMode(mode=pb.MODE_PASS_THROUGH))
    await c.request("sim_control", pb.SimControl(tool_script="read_dtcs"))
    await asyncio.sleep(6)
    s = (await c.request("get_status")).status_rsp
    assert s.lat_p99_us and s.lat_p99_us < 5000, f"bridge p99 latency {s.lat_p99_us} us"
    status = (await c.request("sim_control", pb.SimControl())).sim.status
    assert "tool_result=0" in status, status


@pytest.mark.skipif(not os.environ.get("CA_BLE"), reason="set CA_BLE=1 to run Bluetooth tests")
async def test_ble_pairing_and_auth(serial_client):
    t, c = serial_client
    h = await c.hello()
    await t.console("pair 60")
    found = [a for a, name, _ in await BleTransport.scan(8) if name == h.device_id]
    assert found, f"{h.device_id} not advertising"
    b = await BleTransport(found[0]).open()
    try:
        assert f"id={h.device_id.lower()}" in (await b.info()).lower()
        bc = Client(b)
        p = await bc.pair("pytest-ble")
        await bc.auth(p)
        s = (await bc.request("get_status")).status_rsp
        assert s.transport == pb.TRANSPORT_BLE
        await bc.request("subscribe", pb.Subscribe(id_stats=True, stats_hz=10))
        e = await asyncio.wait_for(bc.events.get(), 5)
        assert e.WhichOneof("body") in ("id_stats", "status")
    finally:
        await b.close()
