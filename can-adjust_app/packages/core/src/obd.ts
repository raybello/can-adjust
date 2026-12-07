/**
 * OBD-II (SAE J1979) decoding: PID formulas, readiness monitors, DTC text.
 * The device returns raw bytes; decoding lives here so tables can be updated
 * without a firmware release.
 */
export interface PidDef {
  pid: number;
  name: string;
  unit: string;
  bytes: number;
  decode: (d: Uint8Array) => number;
  min?: number;
  max?: number;
}

const A = (d: Uint8Array) => d[0] ?? 0;
const B = (d: Uint8Array) => d[1] ?? 0;
const AB = (d: Uint8Array) => (A(d) << 8) | B(d);

export const PIDS: PidDef[] = [
  { pid: 0x04, name: "Engine load", unit: "%", bytes: 1, decode: (d) => (A(d) * 100) / 255, min: 0, max: 100 },
  { pid: 0x05, name: "Coolant temperature", unit: "°C", bytes: 1, decode: (d) => A(d) - 40, min: -40, max: 215 },
  { pid: 0x06, name: "Short-term fuel trim B1", unit: "%", bytes: 1, decode: (d) => (A(d) - 128) * (100 / 128) },
  { pid: 0x07, name: "Long-term fuel trim B1", unit: "%", bytes: 1, decode: (d) => (A(d) - 128) * (100 / 128) },
  { pid: 0x0a, name: "Fuel pressure", unit: "kPa", bytes: 1, decode: (d) => A(d) * 3 },
  { pid: 0x0b, name: "Intake manifold pressure", unit: "kPa", bytes: 1, decode: A },
  { pid: 0x0c, name: "Engine speed", unit: "rpm", bytes: 2, decode: (d) => AB(d) / 4, min: 0, max: 8000 },
  { pid: 0x0d, name: "Vehicle speed", unit: "km/h", bytes: 1, decode: A, min: 0, max: 255 },
  { pid: 0x0e, name: "Timing advance", unit: "°", bytes: 1, decode: (d) => A(d) / 2 - 64 },
  { pid: 0x0f, name: "Intake air temperature", unit: "°C", bytes: 1, decode: (d) => A(d) - 40 },
  { pid: 0x10, name: "MAF air flow", unit: "g/s", bytes: 2, decode: (d) => AB(d) / 100 },
  { pid: 0x11, name: "Throttle position", unit: "%", bytes: 1, decode: (d) => (A(d) * 100) / 255, min: 0, max: 100 },
  { pid: 0x1f, name: "Run time since start", unit: "s", bytes: 2, decode: AB },
  { pid: 0x21, name: "Distance with MIL on", unit: "km", bytes: 2, decode: AB },
  { pid: 0x2f, name: "Fuel level", unit: "%", bytes: 1, decode: (d) => (A(d) * 100) / 255, min: 0, max: 100 },
  { pid: 0x31, name: "Distance since codes cleared", unit: "km", bytes: 2, decode: AB },
  { pid: 0x33, name: "Barometric pressure", unit: "kPa", bytes: 1, decode: A },
  { pid: 0x42, name: "Control module voltage", unit: "V", bytes: 2, decode: (d) => AB(d) / 1000 },
  { pid: 0x46, name: "Ambient air temperature", unit: "°C", bytes: 1, decode: (d) => A(d) - 40 },
  { pid: 0x5c, name: "Engine oil temperature", unit: "°C", bytes: 1, decode: (d) => A(d) - 40 },
  { pid: 0x5e, name: "Engine fuel rate", unit: "L/h", bytes: 2, decode: (d) => AB(d) / 20 },
];

export const PID_BY_ID = new Map(PIDS.map((p) => [p.pid, p]));

/** Split a mode-01 response (41 pid data pid data ...) into per-PID byte arrays. */
export function parseMode01(rsp: Uint8Array): Map<number, Uint8Array> {
  const out = new Map<number, Uint8Array>();
  if (rsp[0] !== 0x41) return out;
  let i = 1;
  while (i < rsp.length) {
    const pid = rsp[i]!;
    const n = pid % 0x20 === 0 || pid === 0x01 ? 4 : (PID_BY_ID.get(pid)?.bytes ?? 1);
    out.set(pid, rsp.slice(i + 1, i + 1 + n));
    i += 1 + n;
  }
  return out;
}

export function decodePid(pid: number, d: Uint8Array): { name: string; value: number; unit: string } | undefined {
  const def = PID_BY_ID.get(pid);
  return def ? { name: def.name, value: def.decode(d), unit: def.unit } : undefined;
}

/** Supported-PID bitmap (PIDs 0x00/0x20/0x40...) -> list of PIDs. */
export function supportedPids(base: number, bitmap: Uint8Array): number[] {
  const out: number[] = [];
  for (let b = 0; b < 32; b++) if (bitmap[b >> 3]! & (0x80 >> (b & 7))) out.push(base + b + 1);
  return out;
}

export interface Readiness {
  mil: boolean;
  dtcCount: number;
  compression: boolean;
  monitors: { name: string; supported: boolean; complete: boolean }[];
}

/** Mode 01 PID 01 (monitor status since DTCs cleared). */
export function decodeReadiness(d: Uint8Array): Readiness {
  const [a = 0, b = 0, c = 0, e = 0] = d;
  const compression = (b & 0x08) !== 0;
  const mon: Readiness["monitors"] = [
    { name: "Misfire", supported: !!(b & 0x01), complete: !(b & 0x10) },
    { name: "Fuel system", supported: !!(b & 0x02), complete: !(b & 0x20) },
    { name: "Components", supported: !!(b & 0x04), complete: !(b & 0x40) },
  ];
  const names = compression
    ? ["NMHC catalyst", "NOx/SCR", "", "Boost pressure", "", "Exhaust gas sensor", "PM filter", "EGR/VVT"]
    : ["Catalyst", "Heated catalyst", "Evaporative system", "Secondary air", "A/C refrigerant", "O2 sensor", "O2 sensor heater", "EGR/VVT"];
  names.forEach((name, i) => {
    if (name) mon.push({ name, supported: !!(c & (1 << i)), complete: !(e & (1 << i)) });
  });
  return { mil: (a & 0x80) !== 0, dtcCount: a & 0x7f, compression, monitors: mon };
}

/** Format a DTC: OBD 16-bit (P0301) or UDS 24-bit with failure-type byte (B1000-11). */
export function dtcText(code: number, uds = false): string {
  const c16 = uds ? (code >> 8) & 0xffff : code & 0xffff;
  const s = `${"PCBU"[(c16 >> 14) & 3]}${(c16 >> 12) & 3}${(c16 & 0xfff).toString(16).toUpperCase().padStart(3, "0")}`;
  return uds && code & 0xff ? `${s}-${(code & 0xff).toString(16).toUpperCase().padStart(2, "0")}` : s;
}

/** UDS DTC status byte (ISO 14229-1 D.2). */
export function dtcStatus(s: number): string[] {
  const bits = ["testFailed", "testFailedThisCycle", "pending", "confirmed", "notCompletedSinceClear", "failedSinceClear", "notCompletedThisCycle", "warningIndicator"];
  return bits.filter((_, i) => s & (1 << i));
}

/**
 * DTC description lookup. `library` is the JSON object { "P0301": "...", ... }
 * (bundled with the apps); user definitions override and extend it.
 */
export class DtcDatabase {
  private user = new Map<string, string>();
  constructor(private readonly library: Record<string, string> = {}) {}
  define(code: string, text: string): void {
    this.user.set(code.toUpperCase(), text);
  }
  describe(code: string): string | undefined {
    const k = code.toUpperCase().slice(0, 5);
    return this.user.get(code.toUpperCase()) ?? this.user.get(k) ?? this.library[k];
  }
  get size(): number {
    return Object.keys(this.library).length + this.user.size;
  }
}

/** WMI -> manufacturer (subset; full decoding via NHTSA vPIC when online). */
const WMI: Record<string, string> = {
  "1HG": "Honda (USA)", "1FA": "Ford", "1FT": "Ford truck", "1FU": "Freightliner", "1G1": "Chevrolet", "1GC": "Chevrolet truck",
  "1N4": "Nissan (USA)", "2HG": "Honda (Canada)", "2T1": "Toyota (Canada)", "3VW": "Volkswagen (Mexico)", "4T1": "Toyota (USA)",
  "5YJ": "Tesla", "JHM": "Honda (Japan)", "JN1": "Nissan (Japan)", "JT2": "Toyota (Japan)", "KMH": "Hyundai", "KNA": "Kia",
  "SAL": "Land Rover", "WAU": "Audi", "WBA": "BMW", "WDD": "Mercedes-Benz", "WF0": "Ford (Germany)", "WP0": "Porsche", "WVW": "Volkswagen", "YV1": "Volvo",
};

export function decodeVin(vin: string): { valid: boolean; wmi: string; manufacturer?: string; modelYear?: number } {
  const v = vin.toUpperCase();
  const valid = /^[A-HJ-NPR-Z0-9]{17}$/.test(v);
  const yearCodes = "ABCDEFGHJKLMNPRSTVWXY123456789";
  const yi = yearCodes.indexOf(v[9] ?? "");
  let modelYear: number | undefined;
  if (yi >= 0) {
    modelYear = 2010 + yi;
    if (modelYear > new Date().getFullYear() + 1) modelYear -= 30;
  }
  return { valid, wmi: v.slice(0, 3), manufacturer: WMI[v.slice(0, 3)], modelYear };
}
