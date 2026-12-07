/** CAN frame model + FrameBatch record decoding + log export formats. */
import type { FrameBatch } from "./gen/canadjust_pb.ts";

export const F_EXT = 1 << 0;
export const F_RTR = 1 << 1;
export const F_FDF = 1 << 2;
export const F_BRS = 1 << 3;
export const F_ESI = 1 << 4;
export const F_TX = 1 << 5;
export const F_BLOCKED = 1 << 6;

export interface Frame {
  tsUs: number; // device monotonic microseconds
  bus: 0 | 1; // 0 vehicle (CAN1), 1 scan tool (CAN2)
  id: number;
  flags: number;
  data: Uint8Array;
}

export const isExt = (f: Frame) => (f.flags & F_EXT) !== 0;

/** Decode FrameBatch.records: u8 flags | u8 bus | u32 id | u8 len | u24 ts_offset | data */
export function decodeBatch(b: Pick<FrameBatch, "baseTsUs" | "records">): Frame[] {
  const r = b.records;
  const dv = new DataView(r.buffer, r.byteOffset, r.byteLength);
  const base = Number(b.baseTsUs);
  const out: Frame[] = [];
  let o = 0;
  while (o + 10 <= r.length) {
    const len = r[o + 6]!;
    if (o + 10 + len > r.length) break;
    out.push({
      flags: r[o]!,
      bus: (r[o + 1]! & 1) as 0 | 1,
      id: dv.getUint32(o + 2, true),
      tsUs: base + (r[o + 7]! | (r[o + 8]! << 8) | (r[o + 9]! << 16)),
      data: r.slice(o + 10, o + 10 + len),
    });
    o += 10 + len;
  }
  return out;
}

const hex = (d: Uint8Array, sep = "") => Array.from(d, (x) => x.toString(16).padStart(2, "0").toUpperCase()).join(sep);
const idStr = (f: Frame) => f.id.toString(16).toUpperCase().padStart(isExt(f) ? 8 : 3, "0");

/** Linux candump -L format: (sec.usec) canX ID#DATA  (FD: ID##<flags>DATA) */
export function toCandump(frames: Frame[], ifnames: [string, string] = ["can0", "can1"]): string {
  return frames
    .map((f) => {
      const t = `(${Math.floor(f.tsUs / 1e6)}.${String(f.tsUs % 1e6).padStart(6, "0")})`;
      const body = f.flags & F_FDF ? `${idStr(f)}##${(f.flags & F_BRS ? 1 : 0) | (f.flags & F_ESI ? 2 : 0)}${hex(f.data)}` : `${idStr(f)}#${hex(f.data)}`;
      return `${t} ${ifnames[f.bus]} ${body}`;
    })
    .join("\n");
}

/** CSV: time_s,bus,direction,id,ext,fd,len,data,blocked */
export function toCsv(frames: Frame[]): string {
  const rows = frames.map((f) =>
    [(f.tsUs / 1e6).toFixed(6), f.bus === 0 ? "vehicle" : "tool", f.flags & F_TX ? "tx" : "rx", `0x${idStr(f)}`, isExt(f) ? 1 : 0, f.flags & F_FDF ? 1 : 0, f.data.length, hex(f.data, " "), f.flags & F_BLOCKED ? 1 : 0].join(","),
  );
  return ["time_s,bus,direction,id,ext,fd,len,data,blocked", ...rows].join("\n");
}

/** Vector ASCII (.asc) — classic CAN lines and CANFD lines. */
export function toAsc(frames: Frame[], start = new Date()): string {
  const t0 = frames[0]?.tsUs ?? 0;
  const lines = [`date ${start.toUTCString()}`, "base hex  timestamps absolute", "no internal events logged"];
  for (const f of frames) {
    const t = ((f.tsUs - t0) / 1e6).toFixed(6).padStart(11);
    const ch = f.bus + 1;
    const dir = f.flags & F_TX ? "Tx" : "Rx";
    const id = idStr(f) + (isExt(f) ? "x" : "");
    if (f.flags & F_FDF) {
      lines.push(`${t} CANFD ${ch} ${dir} ${id} ${f.flags & F_BRS ? 1 : 0} ${f.flags & F_ESI ? 1 : 0} ${dlcOf(f.data.length).toString(16)} ${f.data.length} ${hex(f.data, " ")}`);
    } else {
      lines.push(`${t} ${ch}  ${id.padEnd(16)} ${dir}   d ${f.data.length} ${hex(f.data, " ")}`);
    }
  }
  return lines.join("\n");
}

/** SavvyCAN / GVRET CSV */
export function toSavvyCan(frames: Frame[]): string {
  const rows = frames.map((f) => [f.tsUs, idStr(f), isExt(f) ? "true" : "false", f.flags & F_TX ? "Tx" : "Rx", f.bus, f.data.length, ...Array.from(f.data, (x) => x.toString(16).padStart(2, "0").toUpperCase())].join(","));
  return ["Time Stamp,ID,Extended,Dir,Bus,LEN,D1,D2,D3,D4,D5,D6,D7,D8", ...rows].join("\n");
}

export function dlcOf(len: number): number {
  const t = [0, 1, 2, 3, 4, 5, 6, 7, 8, 12, 16, 20, 24, 32, 48, 64];
  return t.findIndex((x) => x >= len);
}

export { hex };
