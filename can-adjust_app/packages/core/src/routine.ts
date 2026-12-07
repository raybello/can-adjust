/**
 * Routine learning + compilation.
 *
 *   learn transcript (frames seen in LEARN mode)
 *     -> ISO-TP reassembly (passive, both directions)
 *     -> request/response exchanges (NRC 0x78 skipped, functional fan-in)
 *     -> editable Steps (tester-present, polling loops, human pauses,
 *        SecurityAccess gates, session cleanup, pacing)
 *     -> RTN1 image executed by the firmware VM (rtn.c)
 *
 * RTN1 layout and opcodes: can-adjust_fw/components/ca_core/include/ca/rtn.h.
 */
import { F_EXT, F_TX, type Frame } from "./frames.ts";
import { randomBytes } from "./session.ts";

/* ------------------------------------------------------------------ format constants (mirror rtn.h) */
export const RTN_HDR = 64;
export const FLAG = { SECURITY_ACCESS: 1, MODIFIES_VEHICLE: 2, REQUIRE_STATIONARY: 4, REQUIRE_ENGINE_OFF: 8, REQUIRE_ENGINE_ON: 16 } as const;
export const SYSTEMS = ["ECU", "TCM", "ABS", "BCM", "TPMS", "HVAC", "PDU", "BODY", "OTHER"] as const;
export type SystemName = (typeof SYSTEMS)[number];
const OP = { SEND_RAW: 1, REQ: 2, WAIT: 3, TP_START: 4, TP_STOP: 5, PROMPT: 6, CAPTURE: 7, JUMP: 8, JUMP_IF: 9, SET: 10, ADD: 11, PROGRESS: 12, RESULT: 13, EXPECT: 14, REPLAY: 15, CLEANUP: 16, SECURITY_GATE: 17 } as const;
const REQF = { EXT: 1, FUNCTIONAL: 2, TEMPLATE: 4, ALLOW_NRC: 8, ANY: 16 } as const;
const NONE = 0xffff;
const VAR_POLL = 7;
const VAR_PROMPT = 6;

/* ------------------------------------------------------------------ steps (editable source) */
export interface Target {
  tx: number;
  rx: number;
  ext: boolean;
}

export type Step =
  | { op: "req"; target: Target; functional?: boolean; data: string; expect?: { data: string; mask?: string }; timeoutMs?: number; allowNrc?: boolean; note?: string }
  | { op: "poll"; target: Target; data: string; until: { data: string; mask?: string }; intervalMs: number; max: number; note?: string }
  | { op: "wait"; ms: number }
  | { op: "tp_start"; target: Target; intervalMs: number }
  | { op: "tp_stop" }
  | { op: "prompt"; text: string; choices?: string[] }
  | { op: "progress"; pct: number; text: string }
  | { op: "security_gate"; text: string }
  | { op: "cleanup"; target: Target }
  | { op: "raw"; id: number; ext: boolean; data: string }
  | { op: "result"; ok: boolean; text: string };

export interface RoutineSource {
  name: string;
  system: SystemName;
  vin?: string; // pattern: '*' and '?' wildcards, e.g. "1HGCM826*"
  flags: number;
  maxRuntimeS?: number;
  steps: Step[];
}

/* ------------------------------------------------------------------ helpers */
export const toHex = (d: Uint8Array) => Array.from(d, (x) => x.toString(16).padStart(2, "0")).join("");
export function fromHex(s: string): Uint8Array {
  const c = s.replace(/[\s:]/g, "");
  if (c.length % 2) throw new Error(`bad hex '${s}'`);
  return Uint8Array.from(c.match(/../g) ?? [], (b) => parseInt(b, 16));
}

export function respForReq(tx: number, ext: boolean): number {
  return ext ? (0x18da0000 | ((tx & 0xff) << 8) | ((tx >> 8) & 0xff)) >>> 0 : tx + 8;
}
export const isFunctional = (id: number, ext: boolean) => (ext ? (id & 0x1fff0000) === 0x18db0000 : id === 0x7df);

const SID_NAMES: Record<number, string> = {
  0x01: "OBD current data", 0x02: "OBD freeze frame", 0x03: "OBD stored DTCs", 0x04: "OBD clear DTCs", 0x07: "OBD pending DTCs", 0x09: "OBD vehicle info",
  0x0a: "OBD permanent DTCs", 0x10: "Diagnostic session", 0x11: "ECU reset", 0x14: "Clear DTCs", 0x19: "Read DTCs", 0x22: "Read data",
  0x27: "Security access", 0x28: "Communication control", 0x2e: "Write data", 0x2f: "IO control", 0x31: "Routine control", 0x3e: "Tester present", 0x85: "DTC setting",
};

export function describe(data: Uint8Array): string {
  const sid = data[0] ?? 0;
  const n = SID_NAMES[sid] ?? `Service 0x${sid.toString(16)}`;
  if (sid === 0x10) return `${n} ${({ 1: "default", 2: "programming", 3: "extended" } as Record<number, string>)[data[1] ?? 0] ?? data[1]}`;
  if (sid === 0x31) return `${n} 0x${(((data[2] ?? 0) << 8) | (data[3] ?? 0)).toString(16).padStart(4, "0")} ${({ 1: "start", 2: "stop", 3: "results" } as Record<number, string>)[data[1] ?? 0] ?? ""}`;
  if (sid === 0x22 || sid === 0x2e) return `${n} 0x${(((data[1] ?? 0) << 8) | (data[2] ?? 0)).toString(16).padStart(4, "0")}`;
  return n;
}

const MODIFYING = new Set([0x04, 0x11, 0x14, 0x2e, 0x2f, 0x31, 0x28, 0x85]);

/* ------------------------------------------------------------------ passive ISO-TP */
export interface Message {
  tsUs: number;
  bus: 0 | 1;
  id: number;
  ext: boolean;
  data: Uint8Array;
}

export function reassemble(frames: Frame[]): Message[] {
  const open = new Map<string, { ts: number; total: number; parts: number[] }>();
  const out: Message[] = [];
  for (const f of frames) {
    if (f.flags & F_TX || f.data.length < 1) continue; // bridged echoes would duplicate traffic
    const ext = (f.flags & F_EXT) !== 0;
    const key = `${f.bus}:${f.id}:${ext}`;
    const d = f.data;
    const pci = d[0]! >> 4;
    if (pci === 0) {
      let n = d[0]! & 0x0f,
        off = 1;
      if (n === 0) {
        n = d[1] ?? 0;
        off = 2;
      }
      if (n > 0 && off + n <= d.length) out.push({ tsUs: f.tsUs, bus: f.bus, id: f.id, ext, data: d.slice(off, off + n) });
    } else if (pci === 1) {
      let total = ((d[0]! & 0x0f) << 8) | (d[1] ?? 0),
        off = 2;
      if (total === 0) {
        total = ((d[2]! << 24) | (d[3]! << 16) | (d[4]! << 8) | d[5]!) >>> 0;
        off = 6;
      }
      open.set(key, { ts: f.tsUs, total, parts: Array.from(d.slice(off)) });
    } else if (pci === 2) {
      const o = open.get(key);
      if (!o) continue;
      o.parts.push(...d.slice(1));
      if (o.parts.length >= o.total) {
        out.push({ tsUs: o.ts, bus: f.bus, id: f.id, ext, data: Uint8Array.from(o.parts.slice(0, o.total)) });
        open.delete(key);
      }
    }
  }
  return out.sort((a, b) => a.tsUs - b.tsUs);
}

/* ------------------------------------------------------------------ exchanges */
export interface Exchange {
  tsUs: number;
  endUs: number;
  target: Target;
  functional: boolean;
  request: Uint8Array;
  response?: Uint8Array;
  responder?: number;
  pending: number; // NRC 0x78 count
}

export function exchanges(msgs: Message[], toolBus: 0 | 1 = 1): Exchange[] {
  const out: Exchange[] = [];
  const reqs = msgs.filter((m) => m.bus === toolBus);
  const rsps = msgs.filter((m) => m.bus !== toolBus);
  let ri = 0;
  for (let i = 0; i < reqs.length; i++) {
    const q = reqs[i]!;
    const next = reqs[i + 1]?.tsUs ?? Infinity;
    const functional = isFunctional(q.id, q.ext);
    const rx = functional ? 0 : respForReq(q.id, q.ext);
    const ex: Exchange = { tsUs: q.tsUs, endUs: q.tsUs, target: { tx: q.id, rx, ext: q.ext }, functional, request: q.data, pending: 0 };
    while (ri < rsps.length && rsps[ri]!.tsUs < q.tsUs) ri++;
    for (let k = ri; k < rsps.length && rsps[k]!.tsUs < next; k++) {
      const r = rsps[k]!;
      const match = functional ? (r.ext ? (r.id & 0x1fffff00) === 0x18daf100 : r.id >= 0x7e8 && r.id <= 0x7ef) : r.id === rx && r.ext === q.ext;
      if (!match) continue;
      if (r.data[0] === 0x7f && r.data[2] === 0x78) {
        ex.pending++;
        continue;
      }
      if (r.data[0] === 0x7f || r.data[0] === (q.data[0]! + 0x40) % 256) {
        ex.response = r.data;
        ex.responder = r.id;
        ex.endUs = r.tsUs;
        break;
      }
    }
    out.push(ex);
  }
  return out;
}

/* ------------------------------------------------------------------ analysis -> steps */
export interface Analysis {
  steps: Step[];
  flags: number;
  warnings: string[];
  exchanges: Exchange[];
}

const median = (xs: number[]) => (xs.length ? [...xs].sort((a, b) => a - b)[Math.floor(xs.length / 2)]! : 0);
const same = (a: Uint8Array, b: Uint8Array) => a.length === b.length && a.every((x, i) => x === b[i]);
const tkey = (t: Target) => `${t.tx}:${t.ext}`;

export function analyze(frames: Frame[], opts: { humanPauseMs?: number } = {}): Analysis {
  const pauseUs = (opts.humanPauseMs ?? 2500) * 1000;
  const all = exchanges(reassemble(frames));
  const warnings: string[] = [];
  let flags = 0;
  const tp = new Map<string, number[]>();
  const work: Exchange[] = [];
  for (const e of all) {
    if (e.request[0] === 0x3e) {
      const k = tkey(e.target);
      tp.set(k, [...(tp.get(k) ?? []), e.tsUs]);
    } else {
      work.push(e);
    }
  }
  const steps: Step[] = [];
  const cleaned = new Set<string>();
  const tpOn = new Set<string>();
  let lastEnd = work[0]?.tsUs ?? 0;
  let securityNoted = false;
  let lastPct = -10;
  for (let i = 0; i < work.length; ) {
    const e = work[i]!;
    // group identical consecutive requests into a polling loop
    let j = i + 1;
    while (j < work.length && tkey(work[j]!.target) === tkey(e.target) && same(work[j]!.request, e.request)) j++;
    const gap = e.tsUs - lastEnd;
    if (i > 0 && gap > pauseUs) {
      steps.push({ op: "prompt", text: `Pause of ${(gap / 1e6).toFixed(1)} s in the original session (the technician probably acted on the vehicle). Continue when ready.`, choices: ["Continue", "Cancel"] });
    } else if (i > 0 && gap > 50000) {
      steps.push({ op: "wait", ms: Math.round(gap / 1000) });
    }
    const sid = e.request[0]!;
    const pct = Math.round((i / Math.max(1, work.length)) * 100);
    if (pct - lastPct >= 10) {
      steps.push({ op: "progress", pct, text: describe(e.request) });
      lastPct = pct;
    }
    if (sid === 0x27) {
      flags |= FLAG.SECURITY_ACCESS;
      if (!securityNoted) {
        steps.push({ op: "security_gate", text: `Stopped at SecurityAccess (0x27) on module 0x${e.target.tx.toString(16).toUpperCase()}: the module issues a new seed every time, so the key the scan tool sent cannot be replayed.` });
        warnings.push("This procedure uses SecurityAccess (0x27). It will stop at that step on replay.");
        securityNoted = true;
      }
      lastEnd = e.endUs;
      i = j;
      continue;
    }
    if (MODIFYING.has(sid)) flags |= FLAG.MODIFIES_VEHICLE;
    if (!e.functional && sid === 0x10 && e.request[1] !== 0x01 && !cleaned.has(tkey(e.target))) {
      steps.push({ op: "cleanup", target: e.target });
      cleaned.add(tkey(e.target));
    }
    if (!e.functional && sid === 0x10 && e.request[1] === 0x01 && tpOn.has(tkey(e.target))) {
      steps.push({ op: "tp_stop" });
      tpOn.delete(tkey(e.target));
    }
    const nrc = e.response?.[0] === 0x7f;
    const req = toHex(e.request);
    if (j - i >= 2) {
      const last = work[j - 1]!;
      const gaps = [];
      for (let k = i + 1; k < j; k++) gaps.push((work[k]!.tsUs - work[k - 1]!.endUs) / 1000);
      steps.push({
        op: "poll",
        target: e.target,
        data: req,
        until: { data: toHex(last.response ?? new Uint8Array()) },
        intervalMs: Math.max(50, Math.round(median(gaps))),
        max: Math.max(20, (j - i) * 3),
        note: `${describe(e.request)} repeated ${j - i}x until the module reported completion`,
      });
      lastEnd = last.endUs;
    } else {
      if (!e.response) warnings.push(`No response recorded for ${describe(e.request)} (0x${e.target.tx.toString(16)}); the step will tolerate a timeout only if edited.`);
      steps.push({
        op: "req",
        target: e.target,
        functional: e.functional || undefined,
        data: req,
        expect: !nrc && e.response ? { data: toHex(e.response.slice(0, Math.min(e.response.length, sid === 0x31 ? 4 : sid === 0x22 || sid === 0x2e ? 3 : 2))) } : undefined,
        allowNrc: nrc || undefined,
        timeoutMs: e.pending ? 5000 : undefined,
        note: describe(e.request),
      });
      lastEnd = e.endUs;
    }
    // tester present starts after the session change that it keeps alive
    if (!e.functional && sid === 0x10 && e.request[1] !== 0x01) {
      const t = tp.get(tkey(e.target));
      if (t && t.length && !tpOn.has(tkey(e.target))) {
        const iv = t.length > 1 ? median(t.slice(1).map((x, k) => (x - t[k]!) / 1000)) : 2000;
        steps.push({ op: "tp_start", target: e.target, intervalMs: Math.min(4000, Math.max(500, Math.round(iv))) });
        tpOn.add(tkey(e.target));
      }
    }
    i = j;
  }
  if (tpOn.size) steps.push({ op: "tp_stop" });
  steps.push({ op: "result", ok: true, text: "Completed" });
  if (flags & FLAG.MODIFIES_VEHICLE) flags |= FLAG.REQUIRE_STATIONARY;
  return { steps, flags, warnings, exchanges: all };
}

/* ------------------------------------------------------------------ RTN1 assembler */
class Asm {
  code: number[] = [];
  pool: number[] = [];
  private poolIndex = new Map<string, number>();
  private fixups: { at: number; label: string }[] = [];
  private labels = new Map<string, number>();

  blob(d: Uint8Array): number {
    const k = toHex(d);
    const hit = this.poolIndex.get(k);
    if (hit !== undefined) return hit;
    const ref = this.pool.length;
    if (ref + 2 + d.length > 0xfffe) throw new Error("routine too large (pool)");
    this.pool.push(d.length & 0xff, d.length >> 8, ...d);
    this.poolIndex.set(k, ref);
    return ref;
  }
  str(s: string): number {
    return this.blob(new TextEncoder().encode(s));
  }
  label(name: string): void {
    this.labels.set(name, this.code.length);
  }
  op(op: number, operands: number[]): void {
    this.code.push(op, operands.length, ...operands);
  }
  u16(v: number) {
    return [v & 0xff, (v >> 8) & 0xff];
  }
  u32(v: number) {
    return [v & 0xff, (v >>> 8) & 0xff, (v >>> 16) & 0xff, (v >>> 24) & 0xff];
  }
  ref(label: string): number[] {
    this.fixups.push({ at: -1, label }); // position resolved by caller via opRef
    return [0, 0];
  }
  opWithRef(op: number, operands: number[], refAt: number, label: string): void {
    const start = this.code.length;
    this.op(op, operands);
    this.fixups.push({ at: start + 2 + refAt, label });
  }
  resolve(): void {
    for (const f of this.fixups) {
      if (f.at < 0) continue;
      const t = this.labels.get(f.label);
      if (t === undefined) throw new Error(`undefined label ${f.label}`);
      this.code[f.at] = t & 0xff;
      this.code[f.at + 1] = t >> 8;
    }
    if (this.code.length > 0xfffe) throw new Error("routine too large (code)");
  }
}

function pattern(a: Asm, exp: { data: string; mask?: string }): number {
  const d = fromHex(exp.data);
  const m = exp.mask ? fromHex(exp.mask) : new Uint8Array(d.length).fill(0xff);
  const b = new Uint8Array(d.length * 2);
  b.set(d);
  b.set(m.slice(0, d.length), d.length);
  return a.blob(b);
}

function reqOp(a: Asm, t: Target, data: string, flags: number, expectRef: number, timeoutMs: number, failLabel?: string): void {
  const operands = [...a.u32(t.tx), ...a.u32(t.rx), flags | (t.ext ? REQF.EXT : 0), ...a.u16(a.blob(fromHex(data))), ...a.u16(expectRef), ...a.u16(timeoutMs), ...a.u16(NONE), 0, 0];
  if (failLabel) a.opWithRef(OP.REQ, operands, 15, failLabel);
  else a.op(OP.REQ, operands);
}

export function crc32(d: Uint8Array): number {
  let c = 0xffffffff;
  for (const x of d) {
    c ^= x;
    for (let k = 0; k < 8; k++) c = (c >>> 1) ^ (0xedb88320 & -(c & 1));
  }
  return ~c >>> 0;
}

/** Compile editable steps into an RTN1 image. */
export function compile(src: RoutineSource, uuid: Uint8Array = randomBytes(16)): Uint8Array {
  const a = new Asm();
  const system = SYSTEMS.indexOf(src.system);
  if (system < 0) throw new Error(`unknown system ${src.system}`);
  let n = 0;
  const L = () => `L${n++}`;
  let needCancel = false;
  for (const s of src.steps) {
    switch (s.op) {
      case "req": {
        const fl = (s.functional ? REQF.FUNCTIONAL : 0) | (s.allowNrc ? REQF.ALLOW_NRC : 0);
        reqOp(a, s.target, s.data, fl, s.expect ? pattern(a, s.expect) : NONE, s.timeoutMs ?? 0);
        break;
      }
      case "poll": {
        const top = L(),
          fail = L(),
          done = L();
        a.op(OP.SET, [VAR_POLL, ...a.u32(0)]);
        a.label(top);
        a.op(OP.ADD, [VAR_POLL, ...a.u32(1)]);
        a.opWithRef(OP.JUMP_IF, [VAR_POLL, 3, ...a.u32(s.max), 0, 0], 6, fail);
        a.op(OP.WAIT, a.u32(s.intervalMs));
        reqOp(a, s.target, s.data, 0, NONE, 0);
        a.opWithRef(OP.EXPECT, [...a.u16(pattern(a, s.until)), 0, 0], 2, top);
        a.opWithRef(OP.JUMP, [0, 0], 0, done);
        a.label(fail);
        a.op(OP.RESULT, [1, ...a.u16(a.str(`module did not finish: ${s.note ?? describe(fromHex(s.data))}`))]);
        a.label(done);
        break;
      }
      case "wait":
        a.op(OP.WAIT, a.u32(s.ms));
        break;
      case "tp_start":
        a.op(OP.TP_START, [...a.u32(s.target.tx), (s.target.ext ? 1 : 0) | 2, ...a.u16(s.intervalMs)]);
        break;
      case "tp_stop":
        a.op(OP.TP_STOP, []);
        break;
      case "prompt": {
        const ch = (s.choices?.length ? s.choices : ["Continue"]).slice(0, 4);
        a.op(OP.PROMPT, [...a.u16(a.str(s.text)), VAR_PROMPT, ch.length, ...ch.flatMap((c) => a.u16(a.str(c)))]);
        if (ch.length > 1) {
          needCancel = true;
          a.opWithRef(OP.JUMP_IF, [VAR_PROMPT, 0, ...a.u32(ch.length - 1), 0, 0], 6, "cancel");
        }
        break;
      }
      case "progress":
        a.op(OP.PROGRESS, [Math.max(0, Math.min(100, Math.round(s.pct))), ...a.u16(a.str(s.text))]);
        break;
      case "security_gate":
        a.op(OP.SECURITY_GATE, a.u16(a.str(s.text)));
        break;
      case "cleanup":
        a.op(OP.CLEANUP, [...a.u32(s.target.tx), ...a.u32(s.target.rx), s.target.ext ? 1 : 0]);
        break;
      case "raw": {
        const d = fromHex(s.data);
        a.op(OP.SEND_RAW, [...a.u32(s.id), (s.ext ? 1 : 0) | (d.length > 8 ? 2 : 0), ...a.u16(a.blob(d))]);
        break;
      }
      case "result":
        a.op(OP.RESULT, [s.ok ? 0 : 1, ...a.u16(a.str(s.text))]);
        break;
    }
  }
  const end = L();
  a.opWithRef(OP.JUMP, [0, 0], 0, end);
  a.label("cancel");
  a.op(OP.RESULT, [1, ...a.u16(a.str("Cancelled by user"))]);
  a.label(end);
  void needCancel;
  a.resolve();
  const nameRef = a.str(src.name);
  const vinRef = src.vin ? a.str(src.vin) : NONE;
  const code = Uint8Array.from(a.code);
  const pool = Uint8Array.from(a.pool);
  const img = new Uint8Array(RTN_HDR + code.length + pool.length);
  const dv = new DataView(img.buffer);
  img.set(new TextEncoder().encode("RTN1"), 0);
  dv.setUint16(4, 1, true);
  dv.setUint16(6, RTN_HDR, true);
  dv.setUint32(8, src.flags, true);
  img.set(uuid.slice(0, 16), 12);
  img[28] = system;
  img[29] = 0;
  dv.setUint16(30, src.maxRuntimeS ?? 600, true);
  dv.setUint32(32, RTN_HDR, true);
  dv.setUint32(36, code.length, true);
  dv.setUint32(40, RTN_HDR + code.length, true);
  dv.setUint32(44, pool.length, true);
  dv.setUint16(48, nameRef, true);
  dv.setUint16(50, vinRef, true);
  dv.setUint16(52, 8, true);
  img.set(code, RTN_HDR);
  img.set(pool, RTN_HDR + code.length);
  dv.setUint32(60, crc32(img), true);
  return img;
}

export interface RoutineHeader {
  flags: number;
  uuid: Uint8Array;
  system: SystemName;
  name: string;
  vin?: string;
  size: number;
}

export function readHeader(img: Uint8Array): RoutineHeader {
  const dv = new DataView(img.buffer, img.byteOffset, img.byteLength);
  if (new TextDecoder().decode(img.slice(0, 4)) !== "RTN1") throw new Error("not an RTN1 image");
  const copy = img.slice();
  new DataView(copy.buffer).setUint32(60, 0, true);
  if (crc32(copy) !== dv.getUint32(60, true)) throw new Error("RTN1 CRC mismatch");
  const poolOff = dv.getUint32(40, true);
  const str = (ref: number) => {
    if (ref === NONE) return undefined;
    const n = dv.getUint16(poolOff + ref, true);
    return new TextDecoder().decode(img.slice(poolOff + ref + 2, poolOff + ref + 2 + n));
  };
  return { flags: dv.getUint32(8, true), uuid: img.slice(12, 28), system: SYSTEMS[img[28]!] ?? "OTHER", name: str(dv.getUint16(48, true)) ?? "", vin: str(dv.getUint16(50, true)), size: img.length };
}

export function flagText(flags: number): string[] {
  const t: string[] = [];
  if (flags & FLAG.SECURITY_ACCESS) t.push("Needs SecurityAccess (0x27): stops at that step on replay");
  if (flags & FLAG.MODIFIES_VEHICLE) t.push("Changes vehicle state");
  if (flags & FLAG.REQUIRE_STATIONARY) t.push("Vehicle must be stationary");
  if (flags & FLAG.REQUIRE_ENGINE_OFF) t.push("Engine must be off (ignition on)");
  if (flags & FLAG.REQUIRE_ENGINE_ON) t.push("Engine must be running");
  return t;
}
