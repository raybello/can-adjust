/**
 * App services without I/O: UDS/ISO-TP trace decoding, MITM rule presets,
 * firmware release manifests, NHTSA vPIC decoding, catalog index types and
 * logging sessions. Fetching is the host's job; these parse and decide.
 */
import { F_BLOCKED, F_EXT, F_TX, type Frame, hex, toAsc, toCandump, toCsv, toSavvyCan } from "./frames.ts";
import { type Rule, RuleAction, RuleDir } from "./gen/canadjust_pb.ts";
import { describe as describeSid, reassemble } from "./routine.ts";

/* ------------------------------------------------------------------ UDS / trace */
export const NRC: Record<number, string> = {
  0x10: "general reject", 0x11: "service not supported", 0x12: "sub-function not supported", 0x13: "incorrect message length",
  0x14: "response too long", 0x21: "busy, repeat request", 0x22: "conditions not correct", 0x24: "request sequence error",
  0x25: "no response from sub-net", 0x26: "failure prevents execution", 0x31: "request out of range", 0x33: "security access denied",
  0x35: "invalid key", 0x36: "exceeded number of attempts", 0x37: "required time delay not expired", 0x70: "upload/download not accepted",
  0x72: "general programming failure", 0x78: "response pending", 0x7e: "sub-function not supported in active session",
  0x7f: "service not supported in active session",
};

/** One line of text for a diagnostic message (request or response). */
export function udsText(d: Uint8Array): string {
  const sid = d[0] ?? 0;
  if (sid === 0x7f) return `Negative response to ${describeSid(Uint8Array.of(d[1] ?? 0))}: ${NRC[d[2] ?? 0] ?? `NRC 0x${(d[2] ?? 0).toString(16)}`}`;
  if (sid >= 0x40 && sid !== 0x7f) return `${describeSid(Uint8Array.of(sid - 0x40, ...d.subarray(1)))} — positive response`;
  return describeSid(d);
}

export interface DecodedMessage {
  t: number; // first frame ts (µs)
  bus: number;
  id: number;
  ext: boolean;
  len: number;
  data: string; // hex
  text: string;
}

/** ISO-TP reassembled diagnostic messages, decoded (trace "decoded view"). */
export function decodeDiag(frames: Frame[]): DecodedMessage[] {
  const diagIds = frames.filter((f) => isDiagId(f.id, (f.flags & F_EXT) !== 0));
  return reassemble(diagIds).map((m) => ({ t: m.tsUs, bus: m.bus, id: m.id, ext: m.ext, len: m.data.length, data: hex(m.data, " "), text: udsText(m.data) }));
}

export const isDiagId = (id: number, ext: boolean) => (ext ? (id & 0x1ffe0000) === 0x18da0000 || (id & 0x1fff0000) === 0x18db0000 : id >= 0x700 && id <= 0x7ff);

/** One trace row. */
export function frameRow(f: Frame, t0Us: number): { t: string; bus: string; dir: string; id: string; len: number; data: string; flags: string } {
  const ext = (f.flags & F_EXT) !== 0;
  return {
    t: ((f.tsUs - t0Us) / 1e6).toFixed(6),
    bus: f.bus ? "CAN2" : "CAN1",
    dir: f.flags & F_TX ? "TX" : "RX",
    id: f.id.toString(16).toUpperCase().padStart(ext ? 8 : 3, "0"),
    len: f.data.length,
    data: hex(f.data, " "),
    flags: f.flags & F_BLOCKED ? "blocked" : "",
  };
}

export interface TraceFilter {
  bus?: number; // -1 both
  ids?: string; // comma list of hex ids or ranges "700-7ff"
  text?: string; // payload hex substring
  diagOnly?: boolean;
}

export function matchTrace(f: Frame, flt: TraceFilter): boolean {
  if (flt.bus !== undefined && flt.bus >= 0 && f.bus !== flt.bus) return false;
  if (flt.diagOnly && !isDiagId(f.id, (f.flags & F_EXT) !== 0)) return false;
  if (flt.ids && flt.ids.trim()) {
    let ok = false;
    for (const part of flt.ids.split(",").map((s) => s.trim().toLowerCase().replace(/^0x/, "")).filter(Boolean)) {
      const [a, b] = part.split("-");
      const lo = parseInt(a!, 16), hi = b ? parseInt(b, 16) : lo;
      if (f.id >= lo && f.id <= hi) ok = true;
    }
    if (!ok) return false;
  }
  if (flt.text && flt.text.trim()) {
    const q = flt.text.replace(/\s/g, "").toUpperCase();
    if (!hex(f.data).includes(q)) return false;
  }
  return true;
}

/* ------------------------------------------------------------------ MITM presets */
export interface RulePreset {
  id: string;
  name: string;
  description: string;
  defaultAction: RuleAction;
  rules: Omit<Rule, "$typeName" | "$unknown" | "hits">[];
}

const blockSid = (sid: number, label: string, id: number): RulePreset["rules"][number] => ({
  id, dir: RuleDir.DIR_T2V, action: RuleAction.RULE_BLOCK, enabled: true, ext: false, canId: 0x700, mask: 0x700,
  matchPayload: true, isotpOffset: true, payloadOffset: 0, payloadValue: sid, payloadMask: 0xff, label,
});
const blockSidExt = (sid: number, label: string, id: number): RulePreset["rules"][number] => ({
  ...blockSid(sid, label, id), ext: true, canId: 0x18da0000, mask: 0x1fff0000,
});

export const RULE_PRESETS: RulePreset[] = [
  { id: "pass-all", name: "Pass everything", description: "Bridge every frame in both directions (default).", defaultAction: RuleAction.RULE_PASS, rules: [] },
  {
    id: "read-only",
    name: "Read-only scanner",
    description: "The scan tool can read codes and data but cannot clear codes, write data, reset modules, run routines, change communication or DTC settings, or unlock security access.",
    defaultAction: RuleAction.RULE_PASS,
    rules: [
      [0x04, "OBD clear DTCs"], [0x14, "UDS clear DTCs"], [0x11, "ECU reset"], [0x2e, "Write data"], [0x2f, "IO control"],
      [0x31, "Routine control"], [0x28, "Communication control"], [0x85, "DTC setting"], [0x27, "Security access"], [0x34, "Request download"], [0x36, "Transfer data"],
    ].flatMap(([sid, label], i) => [blockSid(sid as number, `${label} (11-bit)`, i * 2 + 1), blockSidExt(sid as number, `${label} (29-bit)`, i * 2 + 2)]),
  },
  {
    id: "obd-only",
    name: "OBD-II only",
    description: "Only legislated OBD-II traffic (0x7DF / 0x7E0–0x7EF) reaches the vehicle; everything else from the tool is blocked.",
    defaultAction: RuleAction.RULE_PASS,
    rules: [
      { id: 1, dir: RuleDir.DIR_T2V, action: RuleAction.RULE_PASS, enabled: true, ext: false, canId: 0x7df, mask: 0x7ff, matchPayload: false, isotpOffset: false, payloadOffset: 0, payloadValue: 0, payloadMask: 0, label: "OBD functional" },
      { id: 2, dir: RuleDir.DIR_T2V, action: RuleAction.RULE_PASS, enabled: true, ext: false, canId: 0x7e0, mask: 0x7f0, matchPayload: false, isotpOffset: false, payloadOffset: 0, payloadValue: 0, payloadMask: 0, label: "OBD physical" },
      { id: 3, dir: RuleDir.DIR_T2V, action: RuleAction.RULE_BLOCK, enabled: true, ext: false, canId: 0, mask: 0, matchPayload: false, isotpOffset: false, payloadOffset: 0, payloadValue: 0, payloadMask: 0, label: "Everything else (11-bit)" },
      { id: 4, dir: RuleDir.DIR_T2V, action: RuleAction.RULE_BLOCK, enabled: true, ext: true, canId: 0, mask: 0, matchPayload: false, isotpOffset: false, payloadOffset: 0, payloadValue: 0, payloadMask: 0, label: "Everything else (29-bit)" },
    ],
  },
  {
    id: "silent-tool",
    name: "Isolate scan tool",
    description: "Nothing from the scan tool reaches the vehicle; the tool still sees vehicle traffic.",
    defaultAction: RuleAction.RULE_PASS,
    rules: [
      { id: 1, dir: RuleDir.DIR_T2V, action: RuleAction.RULE_BLOCK, enabled: true, ext: false, canId: 0, mask: 0, matchPayload: false, isotpOffset: false, payloadOffset: 0, payloadValue: 0, payloadMask: 0, label: "All tool frames (11-bit)" },
      { id: 2, dir: RuleDir.DIR_T2V, action: RuleAction.RULE_BLOCK, enabled: true, ext: true, canId: 0, mask: 0, matchPayload: false, isotpOffset: false, payloadOffset: 0, payloadValue: 0, payloadMask: 0, label: "All tool frames (29-bit)" },
    ],
  },
];

export function describeRule(r: Pick<Rule, "dir" | "action" | "ext" | "canId" | "mask" | "matchPayload" | "isotpOffset" | "payloadOffset" | "payloadValue" | "payloadMask">): string {
  const dir = r.dir === RuleDir.DIR_V2T ? "vehicle → tool" : r.dir === RuleDir.DIR_T2V ? "tool → vehicle" : "both ways";
  const w = r.ext ? 8 : 3;
  const id = r.mask === 0 ? "any ID" : r.mask === (r.ext ? 0x1fffffff : 0x7ff) ? `ID ${r.canId.toString(16).toUpperCase().padStart(w, "0")}` : `ID ${r.canId.toString(16).toUpperCase()} / mask ${r.mask.toString(16).toUpperCase()}`;
  const pl = r.matchPayload ? `, ${r.isotpOffset ? "ISO-TP " : ""}byte ${r.payloadOffset} & ${r.payloadMask.toString(16).toUpperCase()} = ${r.payloadValue.toString(16).toUpperCase().padStart(2, "0")}` : "";
  return `${r.action === RuleAction.RULE_BLOCK ? "Block" : "Pass"} ${id}${r.ext ? " (29-bit)" : ""}${pl}, ${dir}`;
}

/* ------------------------------------------------------------------ firmware releases */
export const RELEASES_API = "https://api.github.com/repos/raybello/can-adjust/releases";

export interface FwVariant {
  version: string;
  size: number;
  sha256: string;
  signature: string;
  url: string;
}
export interface FwManifest {
  format: "canadjust-fw/1";
  version: string;
  variants: Record<string, FwVariant>;
}

export function parseManifest(text: string): FwManifest {
  const m = JSON.parse(text) as FwManifest;
  if (m.format !== "canadjust-fw/1" || !m.variants) throw new Error("not a can-adjust firmware manifest");
  return m;
}

/** -1, 0, 1 by semantic version (pre-release/build suffixes ignored). */
export function compareVersions(a: string, b: string): number {
  const p = (v: string) => v.replace(/^v|^fw-v/, "").split(/[-+]/)[0]!.split(".").map((x) => Number(x) || 0);
  const x = p(a), y = p(b);
  for (let i = 0; i < 3; i++) if ((x[i] ?? 0) !== (y[i] ?? 0)) return (x[i] ?? 0) < (y[i] ?? 0) ? -1 : 1;
  return 0;
}

/** Releases list (GitHub API JSON) -> firmware tags newest first, with their manifest URL. */
export function firmwareReleases(json: { tag_name: string; name?: string; published_at?: string; assets?: { name: string; browser_download_url: string }[] }[]) {
  return json
    .filter((r) => r.tag_name.startsWith("fw-v"))
    .map((r) => ({
      tag: r.tag_name,
      version: r.tag_name.slice(4),
      published: r.published_at ?? "",
      manifestUrl: r.assets?.find((a) => a.name === "manifest.json")?.browser_download_url ?? `https://github.com/raybello/can-adjust/releases/download/${r.tag_name}/manifest.json`,
    }))
    .sort((a, b) => compareVersions(b.version, a.version));
}

export const fromHexString = (s: string) => Uint8Array.from(s.match(/../g) ?? [], (b) => parseInt(b, 16));

/* ------------------------------------------------------------------ NHTSA vPIC */
export const vpicUrl = (vin: string) => `https://vpic.nhtsa.dot.gov/api/vehicles/DecodeVinValues/${encodeURIComponent(vin)}?format=json`;

export interface VehicleDecode {
  make: string;
  model: string;
  year: string;
  trim: string;
  body: string;
  engine: string;
  fuel: string;
  plant: string;
  error: string;
}

export function parseVpic(json: { Results?: Record<string, string>[] }): VehicleDecode {
  const r = json.Results?.[0] ?? {};
  const g = (k: string) => (r[k] ?? "").trim();
  const engine = [g("DisplacementL") && `${Number(g("DisplacementL")).toFixed(1)} L`, g("EngineCylinders") && `${g("EngineCylinders")} cyl`, g("EngineModel")].filter(Boolean).join(" ");
  const err = g("ErrorCode");
  return {
    make: g("Make"), model: g("Model"), year: g("ModelYear"), trim: g("Trim"), body: g("BodyClass"), engine, fuel: g("FuelTypePrimary"),
    plant: [g("PlantCity"), g("PlantCountry")].filter(Boolean).join(", "),
    error: err && !err.startsWith("0") ? g("ErrorText") : "",
  };
}

/* ------------------------------------------------------------------ catalog (browser-safe) */
export const CATALOG_BASE = "https://raw.githubusercontent.com/raybello/can-adjust/main/catalog/";
export interface CatalogItem {
  path: string;
  uuid: string;
  name: string;
  system: string;
  description: string;
  make?: string;
  model?: string;
  years?: string;
  vin_pattern?: string;
  flags: number;
  security_access: boolean;
  modifies_vehicle: boolean;
  author: string;
  verified: boolean;
  created: string;
  sha256: string;
  size: number;
}
export function parseCatalog(text: string): CatalogItem[] {
  const j = JSON.parse(text) as { format?: string; routines?: CatalogItem[] };
  if (j.format !== "canadjust-catalog/1" || !Array.isArray(j.routines)) throw new Error("not a can-adjust catalog index");
  return j.routines;
}

/* ------------------------------------------------------------------ logging sessions */
export type LogFormat = "candump" | "csv" | "asc" | "savvycan";
export const LOG_FORMATS: { id: LogFormat; name: string; ext: string; mime: string }[] = [
  { id: "candump", name: "candump -L", ext: "log", mime: "text/plain" },
  { id: "csv", name: "CSV", ext: "csv", mime: "text/csv" },
  { id: "asc", name: "Vector ASC", ext: "asc", mime: "text/plain" },
  { id: "savvycan", name: "SavvyCAN CSV", ext: "csv", mime: "text/csv" },
];

export interface LogSession {
  id: string;
  name: string;
  vehicle: string;
  notes: string;
  started: number; // epoch ms
  ended: number;
  frames: number;
  dropped: number;
  filter: TraceFilter;
}

/** Export frames, marking dropped-frame gaps as comments where the format has them. */
export function exportLog(fmt: LogFormat, frames: Frame[], gaps: { index: number; dropped: number }[] = [], start = new Date()): string {
  const body = fmt === "candump" ? toCandump(frames) : fmt === "csv" ? toCsv(frames) : fmt === "asc" ? toAsc(frames, start) : toSavvyCan(frames);
  if (!gaps.length) return body;
  const lines = body.split("\n");
  const header = fmt === "candump" ? 0 : fmt === "asc" ? 3 : 1;
  const marker = (g: { dropped: number }) => (fmt === "asc" ? `// gap: ${g.dropped} frames dropped` : fmt === "candump" ? `# gap: ${g.dropped} frames dropped` : `# gap,${g.dropped}`);
  for (const g of [...gaps].sort((a, b) => b.index - a.index)) lines.splice(header + Math.min(g.index, frames.length), 0, marker(g));
  return lines.join("\n");
}

/* ------------------------------------------------------------------ security gateway (SGW) detection */
export interface ScannedModule {
  txId: number;
  rxId: number;
  ext: boolean;
  nrc?: number;
  blocked?: boolean;
}

export interface ModuleScanSummary {
  modules: ScannedModule[];
  accessibleCount: number;
  blockedCount: number;
  gatewaySuspected: boolean;
  gatewayNote: string;
}

/**
 * Distinguish "no response" (ignition off / silent bus) from a security gateway
 * (SGW) blocking non-OBD module access (NRC 0x33 or only OBD 0x7E0..0x7E7 answering).
 */
export function analyzeModuleScan(scan: {
  modules: readonly ScannedModule[];
  gatewaySuspected?: boolean;
  gatewayNote?: string;
}): ModuleScanSummary {
  const modules = scan.modules.map((m) => ({
    txId: m.txId,
    rxId: m.rxId,
    ext: m.ext,
    nrc: m.nrc ?? 0,
    blocked: m.blocked || m.nrc === 0x33,
  }));
  const isObd = (m: ScannedModule) =>
    (!m.ext && m.txId >= 0x7e0 && m.txId <= 0x7e7) ||
    (m.ext && ((m.rxId & 0x1fffff00) >>> 0) === 0x18daf100 && ((m.rxId & 0xff) === 0x10 || (m.rxId & 0xff) === 0x18));

  let blockedCount = 0;
  let obdCount = 0;
  let accessibleNonObd = 0;
  for (const m of modules) {
    if (m.blocked) blockedCount++;
    else if (isObd(m)) obdCount++;
    else accessibleNonObd++;
  }
  const accessibleCount = obdCount + accessibleNonObd;

  let gatewaySuspected = Boolean(scan.gatewaySuspected);
  let gatewayNote = scan.gatewayNote ?? "";
  if (!gatewaySuspected) {
    if (blockedCount > 0) {
      gatewaySuspected = true;
      gatewayNote =
        `Security gateway (SGW) detected: ${blockedCount} non-OBD module${blockedCount === 1 ? "" : "s"} returned NRC 0x33 (access denied). ` +
        "OBD-II remains available; connect behind the gateway for full UDS access.";
    } else if (obdCount > 0 && accessibleNonObd === 0) {
      gatewaySuspected = true;
      gatewayNote =
        `Only OBD-II powertrain module${obdCount === 1 ? "" : "s"} responded (0x7E8+). ` +
        "A security gateway (SGW) may be blocking non-OBD module access from the OBD port.";
    }
  }
  return { modules, accessibleCount, blockedCount, gatewaySuspected, gatewayNote };
}

/* ------------------------------------------------------------------ safety-critical routine classification */
export interface RoutineSafetyInfo {
  safetyCritical: boolean;
  modifiesVehicle: boolean;
  securityAccess: boolean;
  requiresExtraConfirm: boolean;
  warning: string;
}

const SAFETY_CRITICAL_RE = /\b(brake|brakes|abs|epb|parking\s*brake|bleed|caliper|airbag|srs|steering|eps)\b/i;

/**
 * Classify safety-critical routines (brakes, EPB, ABS, SRS, steering, or MODIFIES_VEHICLE)
 * so the UI enforces explicit confirmation and guaranteed cleanup disclosures.
 */
export function classifyRoutineSafety(input: { name: string; system: string; flags: number }): RoutineSafetyInfo {
  const securityAccess = (input.flags & 0x01) !== 0;
  const modifiesVehicle = (input.flags & 0x02) !== 0;
  const safetyCritical = input.system === "ABS" || SAFETY_CRITICAL_RE.test(input.name);
  const requiresExtraConfirm = safetyCritical || modifiesVehicle;
  let warning = "";
  if (safetyCritical) {
    warning =
      "Safety-critical brake / EPB / chassis procedure. Verify wheel chocks, stationary vehicle, and service manual steps. " +
      "Live preconditions are monitored continuously; Abort or disconnect stops tester present and returns modules to default session (0x10 01).";
  } else if (modifiesVehicle) {
    warning =
      "This routine writes vehicle data, runs module routines, or resets modules. " +
      "Abort is always available and returns touched modules to their default session.";
  }
  return { safetyCritical, modifiesVehicle, securityAccess, requiresExtraConfirm, warning };
}
