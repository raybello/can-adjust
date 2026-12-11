import { describe, expect, test } from "bun:test";
import {
  analyze,
  BleDeframer,
  bleFrame,
  buildPackage,
  cobsDecode,
  cobsEncode,
  compile,
  decodeBatch,
  decodeReadiness,
  decodeVin,
  DtcDatabase,
  dtcText,
  F_EXT,
  F_TX,
  flagText,
  FLAG,
  type Frame,
  fromHex,
  newAuthorKey,
  pairBegin,
  pairFinish,
  parseMode01,
  readHeader,
  reassemble,
  SerialDeframer,
  serialFrame,
  Session,
  supportedPids,
  toCandump,
  toCsv,
  verifyPackage,
} from "../src/index.ts";
import { x25519 } from "@noble/curves/ed25519.js";
import { hkdf } from "@noble/hashes/hkdf.js";
import { sha256 } from "@noble/hashes/sha2.js";

describe("framing", () => {
  test("COBS round trip incl. zeros and long runs", () => {
    for (const len of [0, 1, 253, 254, 255, 600]) {
      const d = Uint8Array.from({ length: len }, (_, i) => (i % 7 === 0 ? 0 : i & 0xff));
      const e = cobsEncode(d);
      expect(e.includes(0)).toBe(false);
      expect(cobsDecode(e)).toEqual(d);
    }
  });

  test("serial deframer separates console text and frames", () => {
    const rec = Uint8Array.from([1, 0, 2, 3, 0]);
    const lines: string[] = [];
    const recs: Uint8Array[] = [];
    const d = new SerialDeframer();
    const text = new TextEncoder().encode("I (12) main: hello\n");
    const stream = new Uint8Array([...text, ...serialFrame(rec), ...text]);
    d.push(stream.subarray(0, 7), (r) => recs.push(r), (l) => lines.push(l));
    d.push(stream.subarray(7), (r) => recs.push(r), (l) => lines.push(l));
    expect(recs).toEqual([rec]);
    expect(lines).toEqual(["I (12) main: hello", "I (12) main: hello"]);
  });

  test("BLE chunking reassembles across MTUs", () => {
    const recs = [Uint8Array.from({ length: 700 }, (_, i) => i), Uint8Array.of(9)];
    const out: Uint8Array[] = [];
    const d = new BleDeframer();
    for (const r of recs) for (const c of bleFrame(r, 23)) d.push(c, (x) => out.push(x));
    expect(out).toEqual(recs);
  });
});

describe("session", () => {
  test("pairing + auth + sealing against a simulated device", () => {
    // device side reimplemented with the same primitives as secure.c
    const st = pairBegin();
    const dpriv = x25519.utils.randomSecretKey();
    const dpub = x25519.getPublicKey(dpriv);
    const z = x25519.getSharedSecret(dpriv, st.pub);
    const enc = new TextEncoder();
    const ltk = hkdf(sha256, z, enc.encode("canadjust-pair-v1"), new Uint8Array([...st.clientId, ...st.pub, ...dpub]), 32);
    const { hmac } = require("@noble/hashes/hmac.js");
    const confirm = hmac(sha256, ltk, enc.encode("confirm")).slice(0, 16);
    const p = pairFinish(st, dpub, confirm, "CA-TEST");
    expect(p.ltk).toEqual(ltk);
    const bad = confirm.slice();
    bad[0] ^= 1;
    expect(() => pairFinish(st, dpub, bad, "x")).toThrow();
    const cn = crypto.getRandomValues(new Uint8Array(16)),
      dn = crypto.getRandomValues(new Uint8Array(16));
    const ok = hmac(sha256, ltk, new Uint8Array([...enc.encode("auth-d"), ...cn, ...dn]));
    const s = Session.establish(ltk, cn, dn, ok);
    const rec = s.seal(enc.encode("hello"));
    expect(rec[0]).toBe(2);
    expect(rec.length).toBe(5 + 25);
    expect(() => Session.establish(ltk, cn, dn, new Uint8Array(32))).toThrow();
  });
});

describe("frames + exports", () => {
  test("decode FrameBatch records", () => {
    const r = new Uint8Array([F_EXT, 1, 0xf1, 0x33, 0xdb, 0x18, 2, 0x10, 0x27, 0x00, 0xaa, 0xbb]);
    const f = decodeBatch({ baseTsUs: 1000000n, records: r });
    expect(f).toHaveLength(1);
    expect(f[0]!.id).toBe(0x18db33f1);
    expect(f[0]!.tsUs).toBe(1000000 + 0x2710);
    expect(toCandump(f)).toBe("(1.010000) can1 18DB33F1#AABB");
    expect(toCsv(f).split("\n")[1]).toContain("0x18DB33F1");
  });
});

describe("OBD", () => {
  test("PIDs, readiness, DTCs, VIN", () => {
    const m = parseMode01(fromHex("410c1af80d37057b"));
    expect(m.get(0x0c)).toEqual(Uint8Array.of(0x1a, 0xf8));
    expect(m.get(0x05)).toEqual(Uint8Array.of(0x7b));
    expect(supportedPids(0, fromHex("be1fa813"))).toContain(0x0c);
    const r = decodeReadiness(fromHex("82 07 e5 00".replace(/ /g, "")));
    expect(r.mil).toBe(true);
    expect(r.dtcCount).toBe(2);
    expect(r.monitors.find((x) => x.name === "Catalyst")!.supported).toBe(true);
    expect(dtcText(0x0301)).toBe("P0301");
    expect(dtcText(0x900011, true)).toBe("B1000-11");
    expect(dtcText(0xc155)).toBe("U0155");
    const db = new DtcDatabase({ P0301: "Cylinder 1 Misfire Detected" });
    db.define("B1000", "Custom body fault");
    expect(db.describe("P0301")).toContain("Misfire");
    expect(db.describe("B1000-11")).toBe("Custom body fault");
    expect(decodeVin("1HGCM82633A004352")).toMatchObject({ valid: true, manufacturer: "Honda (USA)", modelYear: 2003 });
  });
});

/* a synthetic learn transcript: extended session, tester present, polling routine, user pause */
function transcript(): Frame[] {
  const f: Frame[] = [];
  let t = 1_000_000;
  const tool = (id: number, bytes: number[]) => f.push({ tsUs: (t += 10_000), bus: 1, id, flags: 0, data: Uint8Array.from([bytes.length, ...bytes, ...Array(7 - bytes.length).fill(0x55)]) });
  const ecu = (id: number, bytes: number[]) => f.push({ tsUs: (t += 5_000), bus: 0, id, flags: 0, data: Uint8Array.from([bytes.length, ...bytes, ...Array(7 - bytes.length).fill(0xcc)]) });
  const echo = (id: number) => f.push({ tsUs: t, bus: 0, id, flags: F_TX, data: Uint8Array.of(2, 0x10, 3) });
  tool(0x760, [0x10, 0x03]);
  echo(0x760);
  ecu(0x768, [0x50, 0x03, 0, 0x32, 1, 0xf4]);
  tool(0x760, [0x3e, 0x80]);
  t += 2_000_000;
  tool(0x760, [0x3e, 0x80]);
  tool(0x760, [0x31, 0x01, 0x02, 0x00, 0x01]);
  ecu(0x768, [0x7f, 0x31, 0x78]);
  ecu(0x768, [0x71, 0x01, 0x02, 0x00]);
  for (let i = 0; i < 4; i++) {
    t += 500_000;
    tool(0x760, [0x31, 0x03, 0x02, 0x00]);
    ecu(0x768, [0x71, 0x03, 0x02, 0x00, i < 3 ? 1 : 0]);
  }
  t += 6_000_000; // technician pause
  tool(0x760, [0x10, 0x01]);
  ecu(0x768, [0x50, 0x01, 0, 0x32, 1, 0xf4]);
  return f;
}

describe("routine learning", () => {
  test("reassembly ignores bridged echoes", () => {
    const msgs = reassemble(transcript());
    expect(msgs.filter((m) => m.bus === 0 && m.id === 0x760)).toHaveLength(0);
  });

  test("analysis finds TP, polling loop, pause, cleanup", () => {
    const a = analyze(transcript());
    const ops = a.steps.map((s) => s.op);
    expect(ops).toContain("cleanup");
    expect(ops).toContain("tp_start");
    expect(ops).toContain("poll");
    expect(ops).toContain("prompt");
    expect(ops.at(-1)).toBe("result");
    const poll = a.steps.find((s) => s.op === "poll")!;
    expect(poll.op === "poll" && poll.until.data).toBe("7103020000");
    expect(a.flags & FLAG.MODIFIES_VEHICLE).toBeTruthy();
    expect(a.flags & FLAG.SECURITY_ACCESS).toBe(0);
  });

  test("security access becomes a gate", () => {
    const f = transcript();
    f.push({ tsUs: 99_000_000, bus: 1, id: 0x752, flags: 0, data: Uint8Array.of(2, 0x27, 1, 0, 0, 0, 0, 0) });
    const a = analyze(f);
    expect(a.flags & FLAG.SECURITY_ACCESS).toBeTruthy();
    expect(a.steps.some((s) => s.op === "security_gate")).toBe(true);
    expect(flagText(a.flags)[0]).toContain("0x27");
  });

  test("compile -> header round trip", () => {
    const a = analyze(transcript());
    const img = compile({ name: "Brake bleed", system: "ABS", vin: "1HGCM826*", flags: a.flags, steps: a.steps });
    const h = readHeader(img);
    expect(h.name).toBe("Brake bleed");
    expect(h.system).toBe("ABS");
    expect(h.vin).toBe("1HGCM826*");
    img[100] ^= 1;
    expect(() => readHeader(img)).toThrow(/CRC/);
  });

  test("package sign + verify + tamper detection", () => {
    const a = analyze(transcript());
    const src = { name: "Brake bleed", system: "ABS" as const, flags: a.flags, steps: a.steps };
    const img = compile(src);
    const key = newAuthorKey();
    const p = buildPackage(img, src, { description: "test", author: "unit" }, key.secret);
    const v = verifyPackage(p);
    expect(v.manifest.name).toBe("Brake bleed");
    expect(v.image).toEqual(img);
    const t = { ...p, manifest: p.manifest.replace("test", "evil") };
    expect(() => verifyPackage(t)).toThrow(/signature/);
  });
});

describe("CAN2 termination helpers", () => {
  test("reads default-on state and builds toggle payload preserving bus settings", async () => {
    const { Bus, buildCan2TerminationConfig, getCan2TerminationState } = await import("../src/client.ts");
    // Defaults to true if tool bus config is absent
    expect(getCan2TerminationState([])).toBe(true);
    const configs = [
      { bus: Bus.VEHICLE, nominalBps: 500000, dataBps: 2000000, fd: true, autoBaud: false, termination: false },
      { bus: Bus.TOOL, nominalBps: 250000, dataBps: 2000000, fd: true, autoBaud: false, termination: true },
    ] as any;
    expect(getCan2TerminationState(configs)).toBe(true);
    const offCfg = buildCan2TerminationConfig(configs, false);
    expect(offCfg).toEqual({
      bus: Bus.TOOL,
      nominalBps: 250000,
      dataBps: 2000000,
      fd: true,
      autoBaud: false,
      termination: false,
    });
    configs[1].termination = false;
    expect(getCan2TerminationState(configs)).toBe(false);
    expect(buildCan2TerminationConfig(configs, true).termination).toBe(true);
  });
});

describe("catalog", () => {
  test("repository catalog verifies and its index is current", async () => {
    const { buildIndex, serializeIndex, validateCatalog } = await import("../src/catalog.ts");
    const { readFileSync } = await import("node:fs");
    const dir = new URL("../../../../catalog", import.meta.url).pathname;
    const { index, errors } = buildIndex(dir);
    expect(errors).toEqual([]);
    expect(index.count).toBeGreaterThanOrEqual(2);
    expect(readFileSync(`${dir}/index.json`, "utf8")).toBe(serializeIndex(index));
    const res = validateCatalog(dir);
    expect(res.ok).toBe(true);
    expect(res.errors).toEqual([]);
  });

  test("safety policy validator accepts valid and rejects unsigned, missing-provenance, and unsafe/unclassified routines", async () => {
    const { validateCatalogPackage } = await import("../src/catalog.ts");
    const a = analyze(transcript());
    const key = newAuthorKey();
    const absSrc = { name: "ABS brake bleed", system: "ABS" as const, flags: a.flags, steps: a.steps };
    const absImg = compile(absSrc);
    const validSafety = {
      tier: "safety_critical" as const,
      preconditions: ["Vehicle stationary on lift", "Brake fluid reservoir topped up"],
      cleanup_steps: ["Return ABS module to default session", "Verify firm brake pedal"],
      warning: "Safety-critical brake bleed routine: verify firm brake pedal before driving.",
    };
    const validMeta = {
      description: "Bleeds all four ABS hydraulic channels on a stationary vehicle.",
      author: "test-author",
      make: "TestMake",
      safety: validSafety,
    };

    // Valid safety_critical brake routine passes
    const validPkg = buildPackage(absImg, absSrc, validMeta, key.secret);
    expect(validateCatalogPackage(validPkg).manifest.safety?.tier).toBe("safety_critical");

    // Unsigned / missing signature is rejected
    const unsigned = { ...validPkg, signature: { alg: "ed25519" as const, pub: "", sig: "" } };
    expect(() => validateCatalogPackage(unsigned)).toThrow(/signature/i);
    const noSig = { ...validPkg, signature: undefined as any };
    expect(() => validateCatalogPackage(noSig)).toThrow(/signature/i);

    // Provenance checks: missing author / invalid created timestamp
    const badAuthor = buildPackage(absImg, absSrc, { ...validMeta, author: " " }, key.secret);
    expect(() => validateCatalogPackage(badAuthor)).toThrow(/provenance.*author/i);
    const badCreated = buildPackage(absImg, absSrc, { ...validMeta, created: "not-a-date" }, key.secret);
    expect(() => validateCatalogPackage(badCreated)).toThrow(/provenance.*created/i);

    // Unclassified (missing safety metadata) MODIFIES_VEHICLE / brake routine is rejected
    const noSafety = buildPackage(absImg, absSrc, { ...validMeta, safety: undefined }, key.secret);
    expect(() => validateCatalogPackage(noSafety)).toThrow(/manifest\.safety/i);

    // Brake/EPB routine classified only as 'service' instead of 'safety_critical' is rejected
    const wrongTier = buildPackage(absImg, absSrc, { ...validMeta, safety: { ...validSafety, tier: "service" } }, key.secret);
    expect(() => validateCatalogPackage(wrongTier)).toThrow(/safety_critical/);

    // Missing preconditions, cleanup_steps, or short warning is rejected
    const noPre = buildPackage(absImg, absSrc, { ...validMeta, safety: { ...validSafety, preconditions: [] } }, key.secret);
    expect(() => validateCatalogPackage(noPre)).toThrow(/preconditions/);
    const noCleanupMeta = buildPackage(absImg, absSrc, { ...validMeta, safety: { ...validSafety, cleanup_steps: [] } }, key.secret);
    expect(() => validateCatalogPackage(noCleanupMeta)).toThrow(/cleanup_steps/);
    const shortWarn = buildPackage(absImg, absSrc, { ...validMeta, safety: { ...validSafety, warning: "Careful" } }, key.secret);
    expect(() => validateCatalogPackage(shortWarn)).toThrow(/warning/);

    // Missing executable cleanup step in source.steps is rejected
    const noCleanupSrc = { ...absSrc, steps: absSrc.steps.filter((s) => s.op !== "cleanup") };
    const noCleanupImg = compile(noCleanupSrc);
    const noCleanupPkg = buildPackage(noCleanupImg, noCleanupSrc, validMeta, key.secret);
    expect(() => validateCatalogPackage(noCleanupPkg)).toThrow(/cleanup.*source\.steps/i);

    // Non-brake MODIFIES_VEHICLE routine passes with tier = 'service', fails with 'read_only'
    const bcmSrc = { name: "Oil life reset", system: "BCM" as const, flags: a.flags, steps: a.steps };
    const bcmImg = compile(bcmSrc);
    const bcmValid = buildPackage(bcmImg, bcmSrc, { ...validMeta, safety: { ...validSafety, tier: "service" } }, key.secret);
    expect(validateCatalogPackage(bcmValid).manifest.safety?.tier).toBe("service");
    const bcmReadOnly = buildPackage(bcmImg, bcmSrc, { ...validMeta, safety: { ...validSafety, tier: "read_only" } }, key.secret);
    expect(() => validateCatalogPackage(bcmReadOnly)).toThrow(/read_only/);
  });
});
