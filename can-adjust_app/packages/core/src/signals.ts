/**
 * Signals: values extracted from CAN frames (DBC or manual definitions) and
 * OBD-II PIDs, under one key space used by graphs and dashboard widgets:
 *   pid:<hex pid>          OBD mode 01 PID (from PollPids responses)
 *   sig:<bus>:<id hex>:<name>  a DBC or manual signal on a raw frame
 */
import type { Frame } from "./frames.ts";
import { F_EXT } from "./frames.ts";

export interface SignalDef {
  name: string;
  /** frame id (29-bit when ext) */
  id: number;
  ext: boolean;
  /** bus 0 vehicle, 1 tool, -1 either */
  bus: number;
  /** DBC start bit (Intel: LSB position; Motorola: MSB position in DBC sawtooth numbering) */
  start: number;
  length: number;
  littleEndian: boolean;
  signed: boolean;
  factor: number;
  offset: number;
  min?: number;
  max?: number;
  unit: string;
  source: "dbc" | "manual";
}

export const sigKey = (d: Pick<SignalDef, "bus" | "id" | "name">) => `sig:${d.bus}:${d.id.toString(16)}:${d.name}`;

/** Raw (unscaled) value of a signal in a payload, or undefined when the payload is too short. */
export function extractRaw(data: Uint8Array, d: Pick<SignalDef, "start" | "length" | "littleEndian" | "signed">): number | undefined {
  let v = 0n;
  if (d.littleEndian) {
    if (d.start + d.length > data.length * 8) return undefined;
    for (let i = d.length - 1; i >= 0; i--) {
      const bit = d.start + i;
      v = (v << 1n) | BigInt((data[bit >> 3]! >> (bit & 7)) & 1);
    }
  } else {
    // Motorola: start = MSB; walk bits MSB->LSB in DBC numbering
    let bit = d.start;
    for (let i = 0; i < d.length; i++) {
      if (bit >> 3 >= data.length || bit < 0) return undefined;
      v = (v << 1n) | BigInt((data[bit >> 3]! >> (bit & 7)) & 1);
      bit = (bit & 7) === 0 ? bit + 15 : bit - 1;
    }
  }
  if (d.signed && v & (1n << BigInt(d.length - 1))) v -= 1n << BigInt(d.length);
  return Number(v);
}

export function decodeSignal(f: Frame, d: SignalDef): number | undefined {
  if (f.id !== d.id || ((f.flags & F_EXT) !== 0) !== d.ext || (d.bus >= 0 && f.bus !== d.bus)) return undefined;
  const raw = extractRaw(f.data, d);
  return raw === undefined ? undefined : raw * d.factor + d.offset;
}

/* ------------------------------------------------------------------ DBC */
export interface DbcMessage {
  id: number;
  ext: boolean;
  name: string;
  dlc: number;
  signals: SignalDef[];
}

/** Parse the BO_/SG_ subset of a DBC file (multiplexing is ignored: muxed signals are kept as plain). */
export function parseDbc(text: string, bus = -1): { messages: DbcMessage[]; errors: string[] } {
  const messages: DbcMessage[] = [];
  const errors: string[] = [];
  let cur: DbcMessage | undefined;
  text.split(/\r?\n/).forEach((line, n) => {
    const bo = /^BO_\s+(\d+)\s+(\w+)\s*:\s*(\d+)/.exec(line);
    if (bo) {
      const raw = Number(bo[1]);
      const ext = raw > 0x7ff || (raw & 0x80000000) !== 0;
      cur = { id: ext ? (raw & 0x1fffffff) >>> 0 : raw, ext, name: bo[2]!, dlc: Number(bo[3]), signals: [] };
      messages.push(cur);
      return;
    }
    const sg = /^\s+SG_\s+(\w+)\s*(?:M|m\d+)?\s*:\s*(\d+)\|(\d+)@([01])([+-])\s*\(([^,]+),([^)]+)\)\s*\[([^|]*)\|([^\]]*)\]\s*"([^"]*)"/.exec(line);
    if (sg) {
      if (!cur) {
        errors.push(`line ${n + 1}: SG_ before any BO_`);
        return;
      }
      cur.signals.push({
        name: sg[1]!, id: cur.id, ext: cur.ext, bus, start: Number(sg[2]), length: Number(sg[3]), littleEndian: sg[4] === "1", signed: sg[5] === "-",
        factor: Number(sg[6]), offset: Number(sg[7]), min: Number(sg[8]), max: Number(sg[9]), unit: sg[10]!, source: "dbc",
      });
    } else if (/^\s+SG_/.test(line)) errors.push(`line ${n + 1}: unreadable signal`);
  });
  return { messages, errors };
}

/** Index signals by frame id for O(1) lookup per frame. */
export class SignalSet {
  private byId = new Map<string, SignalDef[]>();
  readonly all: SignalDef[] = [];
  add(d: SignalDef): void {
    this.remove(d);
    const k = `${d.ext ? "x" : ""}${d.id}`;
    if (!this.byId.has(k)) this.byId.set(k, []);
    this.byId.get(k)!.push(d);
    this.all.push(d);
  }
  remove(d: Pick<SignalDef, "bus" | "id" | "name">): void {
    const key = sigKey(d);
    const i = this.all.findIndex((x) => sigKey(x) === key);
    if (i < 0) return;
    const old = this.all.splice(i, 1)[0]!;
    const k = `${old.ext ? "x" : ""}${old.id}`;
    this.byId.set(k, (this.byId.get(k) ?? []).filter((x) => sigKey(x) !== key));
  }
  forFrame(f: Frame): SignalDef[] {
    return this.byId.get(`${f.flags & F_EXT ? "x" : ""}${f.id}`) ?? [];
  }
  /** Decode every defined signal in a batch of frames. */
  decode(frames: Frame[], cb: (d: SignalDef, v: number, f: Frame) => void): void {
    if (!this.all.length) return;
    for (const f of frames)
      for (const d of this.forFrame(f)) {
        const v = decodeSignal(f, d);
        if (v !== undefined) cb(d, v, f);
      }
  }
}
