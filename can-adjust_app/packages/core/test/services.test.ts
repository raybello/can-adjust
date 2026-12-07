import { describe, expect, test } from "bun:test";
import {
  compareVersions, type Ctx2D, decodeDiag, describeRule, drawHeatMap, drawPlot, exportLog, extractRaw, F_EXT, firmwareReleases, type Frame,
  heatHit, heatLayout, LiveModel, matchTrace, parseCatalog, parseDbc, parseManifest, parseVpic, rateHue, hslRgb, drawBits, RULE_PRESETS, RuleAction, SignalSet, udsText,
} from "../src/index.ts";

const fr = (id: number, data: number[], tsUs = 0, flags = 0, bus: 0 | 1 = 0): Frame => ({ id, data: Uint8Array.from(data), tsUs, flags, bus });

function fakeCtx() {
  const calls: string[] = [];
  const ctx = new Proxy({} as Record<string, unknown>, {
    get: (t, k: string) => (k in t ? t[k] : (...a: unknown[]) => calls.push(`${k}(${a.join(",")})`)),
    set: (t, k: string, v) => (k === "fillStyle" && calls.push(`fillStyle=${v}`), (t[k] = v), true),
  }) as unknown as Ctx2D;
  return { ctx, calls };
}

describe("signals", () => {
  test("Intel and Motorola extraction, signed", () => {
    const d = Uint8Array.of(0x34, 0x12, 0xff, 0x80);
    expect(extractRaw(d, { start: 0, length: 16, littleEndian: true, signed: false })).toBe(0x1234);
    expect(extractRaw(d, { start: 7, length: 16, littleEndian: false, signed: false })).toBe(0x3412);
    expect(extractRaw(d, { start: 16, length: 8, littleEndian: true, signed: true })).toBe(-1);
    expect(extractRaw(d, { start: 30, length: 8, littleEndian: true, signed: false })).toBeUndefined();
  });

  test("DBC parse and decode", () => {
    const dbc = `VERSION ""
BO_ 1024 Engine: 8 ECU
 SG_ RPM : 0|16@1+ (0.25,0) [0|16383] "rpm" Vector__XXX
 SG_ Temp : 23|8@0- (1,-40) [-40|215] "degC" Vector__XXX
BO_ 2566844672 Ext: 8 ECU
 SG_ Speed : 0|8@1+ (1,0) [0|255] "km/h" Vector__XXX
`;
    const { messages, errors } = parseDbc(dbc);
    expect(errors).toEqual([]);
    expect(messages.length).toBe(2);
    expect(messages[1]!.ext).toBe(true);
    expect(messages[1]!.id).toBe(0x18fef100);
    const set = new SignalSet();
    for (const m of messages) for (const s of m.signals) set.add(s);
    const out: Record<string, number> = {};
    set.decode([fr(0x400, [0x40, 0x1f, 0x50, 0x00]), fr(0x18fef100, [88], 0, F_EXT)], (d, v) => (out[d.name] = v));
    expect(out.RPM).toBe(2000);
    expect(out.Speed).toBe(88);
    expect(out.Temp).toBe(40);
  });
});

describe("trace decoding", () => {
  test("UDS text and negative responses", () => {
    expect(udsText(Uint8Array.of(0x10, 0x03))).toBe("Diagnostic session extended");
    expect(udsText(Uint8Array.of(0x7f, 0x27, 0x35))).toContain("invalid key");
    expect(udsText(Uint8Array.of(0x62, 0xf1, 0x90))).toContain("positive response");
  });
  test("ISO-TP reassembly to decoded messages", () => {
    const msgs = decodeDiag([fr(0x7e0, [0x02, 0x10, 0x03, 0, 0, 0, 0, 0], 100), fr(0x7e8, [0x06, 0x50, 0x03, 0, 0x32, 0x01, 0xf4, 0], 200), fr(0x123, [1])]);
    expect(msgs.map((m) => m.text)).toEqual(["Diagnostic session extended", "Diagnostic session extended — positive response"]);
  });
  test("filters", () => {
    const f = fr(0x7e8, [0xde, 0xad]);
    expect(matchTrace(f, { ids: "700-7ff" })).toBe(true);
    expect(matchTrace(f, { ids: "123" })).toBe(false);
    expect(matchTrace(f, { text: "de ad" })).toBe(true);
    expect(matchTrace(f, { bus: 1 })).toBe(false);
    expect(matchTrace(fr(0x100, []), { diagOnly: true })).toBe(false);
  });
});

describe("rules, releases, vPIC, catalog, logs", () => {
  test("read-only preset blocks writes in both addressing modes", () => {
    const p = RULE_PRESETS.find((x) => x.id === "read-only")!;
    expect(p.rules.length).toBe(22);
    expect(p.rules.every((r) => r.action === RuleAction.RULE_BLOCK && r.isotpOffset)).toBe(true);
    expect(describeRule(p.rules[0]!)).toBe("Block ID 700 / mask 700, ISO-TP byte 0 & FF = 04, tool → vehicle");
  });
  test("versions and manifests", () => {
    expect(compareVersions("0.1.10", "0.1.9")).toBe(1);
    expect(compareVersions("fw-v1.0.0", "1.0.0-host")).toBe(0);
    const rel = firmwareReleases([{ tag_name: "fw-v0.1.9" }, { tag_name: "fw-v0.1.10" }, { tag_name: "other" }]);
    expect(rel.map((r) => r.version)).toEqual(["0.1.10", "0.1.9"]);
    const m = parseManifest(JSON.stringify({ format: "canadjust-fw/1", version: "0.1.10", variants: { pcb: { version: "0.1.10", size: 1, sha256: "00", signature: "00", url: "u" } } }));
    expect(m.variants.pcb!.url).toBe("u");
    expect(() => parseManifest("{}")).toThrow();
  });
  test("vPIC", () => {
    const v = parseVpic({ Results: [{ Make: "HONDA", Model: "Accord", ModelYear: "2003", DisplacementL: "2.4", EngineCylinders: "4", ErrorCode: "0" }] });
    expect(v).toMatchObject({ make: "HONDA", model: "Accord", year: "2003", engine: "2.4 L 4 cyl", error: "" });
  });
  test("catalog index", () => {
    expect(parseCatalog(JSON.stringify({ format: "canadjust-catalog/1", routines: [{ name: "x" }] })).length).toBe(1);
    expect(() => parseCatalog("{}")).toThrow();
  });
  test("log export marks gaps", () => {
    const out = exportLog("candump", [fr(0x100, [1], 1_000_000), fr(0x100, [2], 2_000_000)], [{ index: 1, dropped: 5 }]);
    expect(out.split("\n")).toEqual(["(1.000000) can0 100#01", "# gap: 5 frames dropped", "(2.000000) can0 100#02"]);
    expect(exportLog("csv", [fr(0x100, [1])]).split("\n")[0]).toContain("time_s");
  });
});

describe("drawing", () => {
  test("heat map layout, hit test and draw", () => {
    const m = new LiveModel();
    for (let i = 0; i < 300; i++) m.addFrames([fr(0x100 + i, [i & 0xff])], 0);
    m.addFrames([fr(0x7e8, [1], 0, 0, 1)], 0);
    const l = heatLayout(m, 580);
    expect(l.cols).toBe(10);
    expect(l.cells.length).toBe(301);
    expect(l.sections.map((s) => s.count)).toEqual([300, 1]);
    expect(heatHit(l, 1, l.header + 1)!.id).toBe(0x100);
    const { ctx, calls } = fakeCtx();
    drawHeatMap(ctx, l, 580, 400, 100);
    expect(calls.filter((c) => c.startsWith("fillText")).length).toBeGreaterThan(50);
    expect(rateHue(0.01)).toBe(210);
    expect(rateHue(5000)).toBe(0);
    // Exact's native canvas ignores hsl() strings (iOS drew every cell white): colours are rgb().
    expect(calls.filter((c) => c.startsWith("fillStyle=hsl"))).toEqual([]);
    expect(calls.some((c) => /^fillStyle=rgb\(\d+, \d+, \d+\)$/.test(c))).toBe(true);
  });
  test("hslRgb matches CSS hsl()", () => {
    expect(hslRgb(0, 100, 50)).toBe("rgb(255, 0, 0)");
    expect(hslRgb(120, 100, 25)).toBe("rgb(0, 128, 0)");
    expect(hslRgb(210, 65, 40)).toBe("rgb(36, 102, 168)");
    expect(hslRgb(-150, 65, 40)).toBe(hslRgb(210, 65, 40));
    expect(hslRgb(30, 0, 100)).toBe("rgb(255, 255, 255)");
  });
  test("bit flips draw without hsl()", () => {
    const m = new LiveModel();
    for (let i = 0; i < 20; i++) m.addFrames([fr(0x100, [i, 255 - i])], 0);
    const { ctx, calls } = fakeCtx();
    drawBits(ctx, m.ids.values().next().value, 200, 100, 100);
    expect(calls.filter((c) => c.startsWith("fillStyle=hsl"))).toEqual([]);
  });
  test("plot with cursor readout", () => {
    const m = new LiveModel();
    for (let i = 0; i <= 100; i++) m.addSignal("a", "A", "", i * 100, i);
    const { ctx } = fakeCtx();
    const hit = drawPlot(ctx, [m.series.get("a")!], 400, 200, 10_000, { windowMs: 10_000, cursor: 400 - 8 });
    expect(hit!.values[0]!.v).toBe(100);
  });
});
