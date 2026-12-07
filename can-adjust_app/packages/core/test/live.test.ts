import { describe, expect, test } from "bun:test";
import { create, toBinary } from "@bufbuild/protobuf";
import { DeviceClient, DeviceMsgSchema, F_EXT, F_FDF, type Frame, idKey, LiveModel, pump, QueuedTransport, REC_PLAIN, Ring, bleFrame, serialFrame } from "../src/index.ts";

const f = (tsUs: number, id: number, data: number[], flags = 0, bus: 0 | 1 = 0): Frame => ({ tsUs, id, bus, flags, data: Uint8Array.from(data) });

describe("Ring", () => {
  test("keeps the newest items in order", () => {
    const r = new Ring<number>(3);
    for (let i = 1; i <= 5; i++) r.push(i);
    expect(r.length).toBe(3);
    expect(r.slice()).toEqual([3, 4, 5]);
    expect(r.last(2)).toEqual([4, 5]);
    expect(r.at(0)).toBe(3);
    expect(r.total).toBe(5);
  });
});

describe("LiveModel", () => {
  test("rate, jitter, changed bytes and bit flips per ID", () => {
    const m = new LiveModel();
    const frames: Frame[] = [];
    for (let i = 0; i < 50; i++) frames.push(f(i * 10_000, 0x123, [0x00, i & 1 ? 0x80 : 0x00, 7]));
    m.addFrames(frames, 1000);
    const e = m.ids.get(idKey(0, 0x123, false))!;
    expect(e.count).toBe(50);
    expect(e.rate).toBeCloseTo(100, 0);
    expect(e.jitterMs).toBeLessThan(0.5);
    expect(e.changeMask).toBe(0b10);
    expect(e.flips[1 * 8 + 0]).toBe(49); // byte 1, MSB
    expect(e.flips[0]).toBe(0);
    expect(e.history.length).toBeLessThanOrEqual(m.historyDepth);
    expect(m.framesTotal).toBe(50);
  });

  test("extended and FD frames, gaps, sorting and search", () => {
    const m = new LiveModel();
    m.addFrames([f(0, 0x18daf110, [1], F_EXT | F_FDF, 1), f(0, 0x7e8, [2])], 5, 3);
    expect(m.droppedTotal).toBe(3);
    expect(m.gaps[0]).toEqual({ at: 0, dropped: 3, t: 5 });
    expect(m.ids.get(idKey(1, 0x18daf110, true))!.fd).toBe(true);
    expect(m.sortedIds().map((e) => e.id)).toEqual([0x7e8, 0x18daf110]);
    expect(m.sortedIds({ bus: 1 }).length).toBe(1);
    expect(m.sortedIds({ search: "0x7E" }).map((e) => e.id)).toEqual([0x7e8]);
  });

  test("device id statistics", () => {
    const m = new LiveModel();
    m.applyIdStats([{ bus: 0, id: 0x100, ext: false, fd: false, count: 9, rateX10: 500, ageMs: 10, data: Uint8Array.of(1, 2), changeMask: 2n, tx: false, blocked: false } as any], 1000);
    const e = m.ids.get(idKey(0, 0x100, false))!;
    expect(e.rate).toBe(50);
    expect(e.lastSeen).toBe(990);
    expect(e.changeMask).toBe(2);
  });

  test("signal series", () => {
    const m = new LiveModel();
    for (let i = 0; i < 10; i++) m.addSignal("pid:0c", "Engine speed", "rpm", i, i * 100);
    const s = m.series.get("pid:0c")!;
    expect(s.last).toBe(900);
    expect(s.max).toBe(900);
    expect(s.t.length).toBe(10);
  });
});

describe("QueuedTransport", () => {
  const hello = () => {
    const pb = toBinary(DeviceMsgSchema, create(DeviceMsgSchema, { m: { case: "rsp", value: { id: 1, body: { case: "hello", value: { protocolVersion: 1, deviceId: "CA-X" } } } } }));
    const r = new Uint8Array(pb.length + 1);
    r[0] = REC_PLAIN;
    r.set(pb, 1);
    return r;
  };

  test("queues writes until attached, delivers records on pump", async () => {
    const t = new QueuedTransport("ws");
    const c = new DeviceClient(t);
    const sent: Uint8Array[] = [];
    const p = c.hello("t");
    expect(sent.length).toBe(0);
    t.attach((b) => sent.push(b));
    expect(sent.length).toBe(1);
    t.push(hello());
    expect(pump(t, c)).toBe(1);
    expect((await p).deviceId).toBe("CA-X");
  });

  test("BLE chunks reassemble; outgoing records are framed to the MTU", async () => {
    const t = new QueuedTransport("ble", 23);
    const c = new DeviceClient(t);
    const out: Uint8Array[] = [];
    t.attach((b) => out.push(b));
    const p = c.hello("a-long-client-name-to-need-several-chunks");
    expect(out.length).toBeGreaterThan(1);
    expect(Math.max(...out.map((o) => o.length))).toBeLessThanOrEqual(20);
    for (const chunk of bleFrame(hello(), 23)) t.pushBle(chunk);
    pump(t, c);
    expect((await p).deviceId).toBe("CA-X");
  });

  test("serial frames and console text are separated", async () => {
    const t = new QueuedTransport("serial");
    const c = new DeviceClient(t);
    t.attach(() => {});
    const p = c.hello("s");
    const text = new TextEncoder().encode("I (12) boot: hello\n");
    const fr = serialFrame(hello());
    const all = new Uint8Array(text.length + fr.length);
    all.set(text);
    all.set(fr, text.length);
    t.pushSerial(all);
    pump(t, c);
    expect((await p).deviceId).toBe("CA-X");
    expect(t.text).toEqual(["I (12) boot: hello"]);
  });

  test("tick() expires requests without timers", async () => {
    const t = new QueuedTransport("ws");
    const c = new DeviceClient(t);
    const p = c.request({ case: "getStatus", value: {} }, 100);
    c.tick(Date.now() + 200);
    await expect(p).rejects.toThrow(/timeout/);
    expect(c.inFlight).toBe(0);
  });

  test("closing rejects pending requests", async () => {
    const t = new QueuedTransport("ws");
    const c = new DeviceClient(t);
    const p = c.hello("x");
    t.closed("gone");
    await expect(p).rejects.toThrow(/closed/);
  });
});
