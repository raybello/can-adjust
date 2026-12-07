// Logging: app-side recording of the frame stream (plan decision 12), with
// filters, session metadata and marked gaps. A session is kept as
//   app:/data/logs/<id>.json  metadata
//   app:/data/logs/<id>.bin   frames: u64 ts_us | u8 flags | u8 bus | u32 id | u8 len | data
// and exported on demand to candump / CSV / ASC / SavvyCAN.
import { type Frame, type LogFormat, type LogSession, matchTrace, type TraceFilter } from '../core/index.ts';

export const LOG_DIR = 'app:/data/logs';
const MAX_FRAMES = 2_000_000;

export const recorder = {
  active: false,
  session: undefined as LogSession | undefined,
  frames: [] as Frame[],
  gaps: [] as { index: number; dropped: number }[],
  count: 0,
  add(frames: Frame[], dropped: number): void {
    if (!this.active || !this.session) return;
    if (dropped) {
      this.gaps.push({ index: this.frames.length, dropped });
      this.session.dropped += dropped;
    }
    for (const f of frames) {
      if (this.frames.length >= MAX_FRAMES) break;
      if (matchTrace(f, this.session.filter)) this.frames.push(f);
    }
    this.count = this.frames.length;
  },
  start(s: LogSession): void {
    this.session = s;
    this.frames = [];
    this.gaps = [];
    this.count = 0;
    this.active = true;
  },
  stop(now: number): { session: LogSession; frames: Frame[]; gaps: { index: number; dropped: number }[] } | undefined {
    if (!this.session) return undefined;
    this.active = false;
    const out = { session: { ...this.session, ended: now, frames: this.frames.length }, frames: this.frames, gaps: this.gaps };
    this.session = undefined;
    this.frames = [];
    this.gaps = [];
    this.count = 0;
    return out;
  },
};

export function packFrames(frames: Frame[]): Uint8Array {
  let n = 0;
  for (const f of frames) n += 16 + f.data.length;
  const out = new Uint8Array(n);
  const dv = new DataView(out.buffer);
  let o = 0;
  for (const f of frames) {
    dv.setBigUint64(o, BigInt(Math.max(0, Math.floor(f.tsUs))), true);
    out[o + 8] = f.flags;
    out[o + 9] = f.bus;
    dv.setUint32(o + 10, f.id, true);
    out[o + 14] = f.data.length;
    out.set(f.data, o + 16);
    o += 16 + f.data.length;
  }
  return out;
}

export function unpackFrames(b: Uint8Array): Frame[] {
  const dv = new DataView(b.buffer, b.byteOffset, b.byteLength);
  const out: Frame[] = [];
  let o = 0;
  while (o + 16 <= b.length) {
    const len = b[o + 14]!;
    out.push({ tsUs: Number(dv.getBigUint64(o, true)), flags: b[o + 8]!, bus: (b[o + 9]! & 1) as 0 | 1, id: dv.getUint32(o + 10, true), data: b.slice(o + 16, o + 16 + len) });
    o += 16 + len;
  }
  return out;
}

export type { LogFormat, TraceFilter };
