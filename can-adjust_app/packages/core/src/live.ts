/**
 * Live data model: what the apps show while connected. Fed with decoded frames
 * (FrameBatch) or the device's per-ID statistics (IdStats), it keeps
 *   - a bounded frame ring for the trace and logging,
 *   - per-ID entries for the heat map and the ID detail (rate, jitter, payload
 *     history, per-bit flip counts, changed bytes),
 *   - signal time series for graphs and dashboard widgets,
 *   - the device log.
 * Everything is O(1) per frame; the UI reads snapshots at <= 30 Hz.
 * Times are app milliseconds (`now`) except frame timestamps (device µs).
 */
import { F_BLOCKED, F_EXT, F_FDF, F_TX, type Frame } from "./frames.ts";
import type { IdStat } from "./gen/canadjust_pb.ts";

export const idKey = (bus: number, id: number, ext: boolean) => `${bus}:${ext ? "x" : ""}${id.toString(16)}`;

export interface IdEntry {
  key: string;
  bus: number;
  id: number;
  ext: boolean;
  fd: boolean;
  count: number;
  /** frames per second (EWMA over inter-arrival times, or the device's value) */
  rate: number;
  /** mean absolute deviation of the period, ms */
  jitterMs: number;
  periodMs: number;
  firstSeen: number;
  lastSeen: number;
  lastTsUs: number;
  data: Uint8Array;
  /** bytes that changed in the last frame (bit i = byte i) */
  changeMask: number;
  /** app time each byte last changed */
  byteChangedAt: number[];
  /** last payloads, newest last */
  history: { t: number; data: Uint8Array }[];
  /** per-bit flip counts, index byte*8 + bit (bit 7 = MSB) */
  flips: Uint32Array;
  tx: boolean;
  blocked: number;
}

export interface LogLine {
  t: number; // app ms
  level: number; // 0 error 1 warn 2 info 3 debug
  tag: string;
  msg: string;
}

export class Ring<T> {
  private buf: (T | undefined)[];
  private head = 0;
  private n = 0;
  total = 0;
  constructor(readonly capacity: number) {
    this.buf = new Array(capacity);
  }
  push(v: T): void {
    this.buf[(this.head + this.n) % this.capacity] = v;
    if (this.n < this.capacity) this.n++;
    else this.head = (this.head + 1) % this.capacity;
    this.total++;
  }
  get length(): number {
    return this.n;
  }
  /** i = 0 is the oldest kept item */
  at(i: number): T | undefined {
    if (i < 0 || i >= this.n) return undefined;
    return this.buf[(this.head + i) % this.capacity];
  }
  /** items [from, to) by index (oldest = 0) */
  slice(from = 0, to = this.n): T[] {
    const out: T[] = [];
    for (let i = Math.max(0, from); i < Math.min(this.n, to); i++) out.push(this.buf[(this.head + i) % this.capacity]!);
    return out;
  }
  last(k: number): T[] {
    return this.slice(this.n - k, this.n);
  }
  clear(): void {
    this.head = this.n = 0;
  }
}

export interface Series {
  key: string;
  name: string;
  unit: string;
  t: Ring<number>;
  v: Ring<number>;
  last: number;
  min: number;
  max: number;
}

export class LiveModel {
  readonly frames: Ring<Frame>;
  readonly ids = new Map<string, IdEntry>();
  readonly series = new Map<string, Series>();
  readonly logs: Ring<LogLine>;
  historyDepth = 32;
  framesTotal = 0;
  droppedTotal = 0;
  blockedTotal = 0;
  /** gaps (dropped frames) as [frame index in the ring's total numbering, count] */
  readonly gaps: { at: number; dropped: number; t: number }[] = [];
  private rateWin = { t: 0, frames: 0, fps: 0 };

  constructor(opts: { frameCapacity?: number; logCapacity?: number } = {}) {
    this.frames = new Ring(opts.frameCapacity ?? 100_000);
    this.logs = new Ring(opts.logCapacity ?? 2000);
  }

  private entry(bus: number, id: number, ext: boolean, now: number, data: Uint8Array): IdEntry {
    const key = idKey(bus, id, ext);
    let e = this.ids.get(key);
    if (!e) {
      e = {
        key, bus, id, ext, fd: false, count: 0, rate: 0, jitterMs: 0, periodMs: 0, firstSeen: now, lastSeen: now, lastTsUs: -1,
        data, changeMask: 0, byteChangedAt: new Array(64).fill(0), history: [], flips: new Uint32Array(64 * 8), tx: false, blocked: 0,
      };
      this.ids.set(key, e);
    }
    return e;
  }

  /** Add decoded frames (one FrameBatch). `dropped` marks a gap before them. */
  addFrames(frames: Frame[], now: number, dropped = 0): void {
    if (dropped > 0) {
      this.droppedTotal += dropped;
      this.gaps.push({ at: this.frames.total, dropped, t: now });
      if (this.gaps.length > 1000) this.gaps.shift();
    }
    for (const f of frames) {
      this.frames.push(f);
      this.framesTotal++;
      if (f.flags & F_BLOCKED) this.blockedTotal++;
      const e = this.entry(f.bus, f.id, (f.flags & F_EXT) !== 0, now, f.data);
      e.fd ||= (f.flags & F_FDF) !== 0;
      e.tx ||= (f.flags & F_TX) !== 0;
      if (f.flags & F_BLOCKED) e.blocked++;
      if (e.lastTsUs >= 0 && f.tsUs > e.lastTsUs) {
        const p = (f.tsUs - e.lastTsUs) / 1000;
        if (e.periodMs === 0) e.periodMs = p;
        else {
          e.jitterMs = e.jitterMs * 0.9 + Math.abs(p - e.periodMs) * 0.1;
          e.periodMs = e.periodMs * 0.9 + p * 0.1;
        }
        e.rate = e.periodMs > 0 ? 1000 / e.periodMs : 0;
      }
      let mask = 0;
      const old = e.data;
      if (e.count > 0) {
        const n = Math.max(old.length, f.data.length);
        for (let i = 0; i < n && i < 64; i++) {
          const x = (old[i] ?? 0) ^ (f.data[i] ?? 0);
          if (x) {
            mask |= i < 31 ? 1 << i : 0;
            e.byteChangedAt[i] = now;
            for (let b = 0; b < 8; b++) if (x & (0x80 >> b)) e.flips[i * 8 + b]!++;
          }
        }
      }
      e.changeMask = mask;
      e.data = f.data;
      e.count++;
      e.lastSeen = now;
      e.lastTsUs = f.tsUs;
      if (mask || e.history.length === 0) {
        e.history.push({ t: now, data: f.data });
        if (e.history.length > this.historyDepth) e.history.shift();
      }
    }
  }

  /** Merge the device's per-ID statistics (used when the raw stream is not subscribed). */
  applyIdStats(stats: IdStat[], now: number): void {
    for (const s of stats) {
      const e = this.entry(s.bus, s.id, s.ext, now - s.ageMs, s.data);
      const changed = Number(s.changeMask & 0xffffffffn);
      if (changed) {
        for (let i = 0; i < Math.min(64, s.data.length); i++)
          if (changed & (1 << i)) {
            e.byteChangedAt[i] = now - s.ageMs;
            const x = (e.data[i] ?? 0) ^ (s.data[i] ?? 0);
            for (let b = 0; b < 8; b++) if (x & (0x80 >> b)) e.flips[i * 8 + b]!++;
          }
        e.history.push({ t: now - s.ageMs, data: s.data });
        if (e.history.length > this.historyDepth) e.history.shift();
      }
      e.fd ||= s.fd;
      e.tx ||= s.tx;
      if (s.blocked) e.blocked++;
      e.count = Math.max(e.count, s.count);
      e.rate = s.rateX10 / 10;
      e.periodMs = e.rate > 0 ? 1000 / e.rate : 0;
      e.changeMask = changed;
      e.data = s.data;
      e.lastSeen = Math.max(e.lastSeen, now - s.ageMs);
    }
  }

  addSignal(key: string, name: string, unit: string, t: number, v: number, capacity = 6000): void {
    let s = this.series.get(key);
    if (!s) {
      s = { key, name, unit, t: new Ring(capacity), v: new Ring(capacity), last: v, min: v, max: v };
      this.series.set(key, s);
    }
    s.t.push(t);
    s.v.push(v);
    s.last = v;
    s.min = Math.min(s.min, v);
    s.max = Math.max(s.max, v);
  }

  addLog(line: LogLine): void {
    this.logs.push(line);
  }

  /** Frames per second over the last window (call at a steady cadence). */
  fps(now: number): number {
    const w = this.rateWin;
    if (w.t === 0) {
      w.t = now;
      w.frames = this.framesTotal;
    } else if (now - w.t >= 1000) {
      w.fps = Math.round(((this.framesTotal - w.frames) * 1000) / (now - w.t));
      w.t = now;
      w.frames = this.framesTotal;
    }
    return w.fps;
  }

  /** IDs ordered for display. */
  sortedIds(opts: { bus?: number; sort?: "id" | "rate" | "recent"; search?: string } = {}): IdEntry[] {
    let list = [...this.ids.values()];
    if (opts.bus !== undefined && opts.bus >= 0) list = list.filter((e) => e.bus === opts.bus);
    if (opts.search) {
      const q = opts.search.toLowerCase().replace(/^0x/, "");
      list = list.filter((e) => e.id.toString(16).includes(q));
    }
    const s = opts.sort ?? "id";
    list.sort((a, b) =>
      s === "rate" ? b.rate - a.rate || a.id - b.id : s === "recent" ? b.lastSeen - a.lastSeen || a.id - b.id : a.bus - b.bus || a.id - b.id || Number(a.ext) - Number(b.ext),
    );
    return list;
  }

  clear(): void {
    this.frames.clear();
    this.ids.clear();
    this.series.clear();
    this.gaps.length = 0;
    this.framesTotal = this.droppedTotal = this.blockedTotal = 0;
  }
}
