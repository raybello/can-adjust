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

/** Standard OBD-II (5-char, e.g. P0300/U0100/C0035/B0001) or UDS 24-bit (e.g. B1000-11) DTC code pattern. */
export const DTC_CODE_RE = /^[PCBU][0-9A-F]{4}(-[0-9A-F]{2})?$/;

export function normalizeDtcCode(code: string): string {
  return code.trim().toUpperCase();
}

export function isValidDtcCode(code: string): boolean {
  return DTC_CODE_RE.test(normalizeDtcCode(code));
}

export interface DtcImportResult {
  entries: Record<string, string>;
  imported: number;
  skipped: number;
  errors: string[];
}

export interface DtcLookupResult {
  code: string;
  description: string;
  source: "user" | "bundled";
}

function collectDtcEntry(
  rawCode: unknown,
  rawDesc: unknown,
  label: string,
  entries: Record<string, string>,
  errors: string[],
): boolean {
  if (typeof rawCode !== "string" || typeof rawDesc !== "string") {
    errors.push(`${label}: code and description must be strings`);
    return false;
  }
  const code = normalizeDtcCode(rawCode);
  const desc = rawDesc.trim();
  if (!isValidDtcCode(code)) {
    errors.push(`${label}: invalid DTC code "${rawCode.trim()}"`);
    return false;
  }
  if (!desc) {
    errors.push(`${label}: empty description for ${code}`);
    return false;
  }
  entries[code] = desc;
  return true;
}

/**
 * Parse a user-supplied JSON DTC dictionary.
 * Accepts:
 * - flat object: `{ "P0300": "Random/Multiple Cylinder Misfire Detected" }`
 * - wrapped object: `{ "codes": { ... } }` or `{ "dtc": { ... } }` or `{ "entries": [...] }`
 * - array of objects: `[ { "code": "P0300", "description": "..." } ]`
 */
export function parseDtcJson(text: string): DtcImportResult {
  const cleaned = text.replace(/^\uFEFF/, "").trim();
  const parsed: unknown = JSON.parse(cleaned);
  const entries: Record<string, string> = {};
  const errors: string[] = [];
  let skipped = 0;

  const consumeArray = (arr: unknown[]) => {
    arr.forEach((item, idx) => {
      if (!item || typeof item !== "object" || Array.isArray(item)) {
        errors.push(`item ${idx}: expected object with code and description`);
        skipped++;
        return;
      }
      const rec = item as Record<string, unknown>;
      const rawCode = rec.code ?? rec.dtc;
      const rawDesc = rec.description ?? rec.text ?? rec.desc;
      if (!collectDtcEntry(rawCode, rawDesc, `item ${idx}`, entries, errors)) skipped++;
    });
  };

  const consumeRecord = (rec: Record<string, unknown>) => {
    for (const [k, v] of Object.entries(rec)) {
      if (!collectDtcEntry(k, v, `key "${k}"`, entries, errors)) skipped++;
    }
  };

  if (Array.isArray(parsed)) {
    consumeArray(parsed);
  } else if (parsed && typeof parsed === "object") {
    const obj = parsed as Record<string, unknown>;
    if (Array.isArray(obj.entries)) {
      consumeArray(obj.entries);
    } else if (Array.isArray(obj.codes)) {
      consumeArray(obj.codes);
    } else if (obj.codes && typeof obj.codes === "object" && !Array.isArray(obj.codes)) {
      consumeRecord(obj.codes as Record<string, unknown>);
    } else if (obj.dtc && typeof obj.dtc === "object" && !Array.isArray(obj.dtc)) {
      consumeRecord(obj.dtc as Record<string, unknown>);
    } else {
      consumeRecord(obj);
    }
  } else {
    throw new Error("DTC JSON must be an object or array");
  }

  return { entries, imported: Object.keys(entries).length, skipped, errors };
}

function parseCsvRow(line: string): string[] {
  const fields: string[] = [];
  let cur = "";
  let inQuotes = false;
  for (let i = 0; i < line.length; i++) {
    const ch = line[i]!;
    if (inQuotes) {
      if (ch === '"') {
        if (line[i + 1] === '"') {
          cur += '"';
          i++;
        } else {
          inQuotes = false;
        }
      } else {
        cur += ch;
      }
    } else if (ch === '"') {
      inQuotes = true;
    } else if (ch === ",") {
      fields.push(cur);
      cur = "";
    } else {
      cur += ch;
    }
  }
  fields.push(cur);
  return fields;
}

/**
 * Parse a user-supplied CSV DTC dictionary (`code,description`).
 * Supports RFC 4180 quoting, UTF-8 BOM, `#` comment lines, and optional header rows.
 */
export function parseDtcCsv(text: string): DtcImportResult {
  const cleaned = text.replace(/^\uFEFF/, "");
  const lines = cleaned.split(/\r?\n/);
  const entries: Record<string, string> = {};
  const errors: string[] = [];
  let skipped = 0;
  let sawDataRow = false;

  lines.forEach((rawLine, idx) => {
    const line = rawLine.trim();
    if (!line || line.startsWith("#")) return;
    const cols = parseCsvRow(rawLine);
    const col0 = (cols[0] ?? "").trim();
    const col1 = (cols[1] ?? "").trim();

    if (!sawDataRow && /^(code|dtc|trouble[_\s-]?code)$/i.test(col0)) {
      sawDataRow = true;
      return;
    }
    sawDataRow = true;

    if (cols.length < 2) {
      errors.push(`line ${idx + 1}: expected "code,description"`);
      skipped++;
      return;
    }
    if (!collectDtcEntry(col0, col1, `line ${idx + 1}`, entries, errors)) skipped++;
  });

  return { entries, imported: Object.keys(entries).length, skipped, errors };
}

/** Auto-detect JSON or CSV and parse a user-supplied DTC library file. */
export function parseDtcLibrary(text: string, format?: "json" | "csv"): DtcImportResult {
  const fmt = format ?? (/^\s*[\[{]/.test(text.replace(/^\uFEFF/, "")) ? "json" : "csv");
  return fmt === "json" ? parseDtcJson(text) : parseDtcCsv(text);
}

function csvEscape(value: string): string {
  return /[",\r\n]/.test(value) ? `"${value.replace(/"/g, '""')}"` : value;
}

/**
 * DTC description lookup. `library` is an optional bundled JSON object
 * `{ "P0301": "...", ... }` (empty `{}` in distributable builds); user
 * definitions always take precedence over bundled entries.
 */
export class DtcDatabase {
  private readonly bundled = new Map<string, string>();
  private user = new Map<string, string>();

  constructor(library: Record<string, string> = {}) {
    for (const [k, v] of Object.entries(library)) {
      const code = normalizeDtcCode(k);
      const desc = typeof v === "string" ? v.trim() : "";
      if (isValidDtcCode(code) && desc) this.bundled.set(code, desc);
    }
  }

  define(code: string, text: string): void {
    const c = normalizeDtcCode(code);
    if (!isValidDtcCode(c)) throw new Error(`Invalid DTC code "${code}"`);
    const desc = text.trim();
    if (!desc) {
      this.user.delete(c);
    } else {
      this.user.set(c, desc);
    }
  }

  remove(code: string): boolean {
    return this.user.delete(normalizeDtcCode(code));
  }

  clearUser(): void {
    this.user.clear();
  }

  importUser(entries: Record<string, string>, options?: { replace?: boolean }): DtcImportResult {
    const validated: Record<string, string> = {};
    const errors: string[] = [];
    let skipped = 0;
    for (const [k, v] of Object.entries(entries)) {
      if (!collectDtcEntry(k, v, `key "${k}"`, validated, errors)) skipped++;
    }
    if (options?.replace) this.user.clear();
    for (const [k, v] of Object.entries(validated)) this.user.set(k, v);
    return { entries: validated, imported: Object.keys(validated).length, skipped, errors };
  }

  importUserText(text: string, options?: { format?: "json" | "csv"; replace?: boolean }): DtcImportResult {
    const res = parseDtcLibrary(text, options?.format);
    if (options?.replace) this.user.clear();
    for (const [k, v] of Object.entries(res.entries)) this.user.set(k, v);
    return res;
  }

  lookup(code: string): DtcLookupResult | undefined {
    const exact = normalizeDtcCode(code);
    const base = exact.slice(0, 5);
    const userExact = this.user.get(exact);
    if (userExact !== undefined) return { code: exact, description: userExact, source: "user" };
    const userBase = this.user.get(base);
    if (userBase !== undefined) return { code: base, description: userBase, source: "user" };
    const bundledExact = this.bundled.get(exact);
    if (bundledExact !== undefined) return { code: exact, description: bundledExact, source: "bundled" };
    const bundledBase = this.bundled.get(base);
    if (bundledBase !== undefined) return { code: base, description: bundledBase, source: "bundled" };
    return undefined;
  }

  describe(code: string): string | undefined {
    return this.lookup(code)?.description;
  }

  isUserDefined(code: string): boolean {
    return this.lookup(code)?.source === "user";
  }

  userDefinitions(): Record<string, string> {
    const out: Record<string, string> = {};
    for (const k of [...this.user.keys()].sort()) out[k] = this.user.get(k)!;
    return out;
  }

  exportUserJson(): string {
    return JSON.stringify(this.userDefinitions(), null, 2) + "\n";
  }

  exportUserCsv(): string {
    const rows = ["code,description"];
    for (const [code, desc] of Object.entries(this.userDefinitions())) {
      rows.push(`${code},${csvEscape(desc)}`);
    }
    return rows.join("\n") + "\n";
  }

  get bundledSize(): number {
    return this.bundled.size;
  }

  get userSize(): number {
    return this.user.size;
  }

  get size(): number {
    if (this.user.size === 0) return this.bundled.size;
    if (this.bundled.size === 0) return this.user.size;
    let total = this.bundled.size;
    for (const k of this.user.keys()) {
      if (!this.bundled.has(k)) total++;
    }
    return total;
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
