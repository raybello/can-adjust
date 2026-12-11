/**
 * Community routine catalog (catalog/ in the public repository).
 *
 *   catalog/routines/<make>/<slug>.cadj   signed packages (see package.ts)
 *   catalog/trusted-keys.json             maintainer keys -> "verified" badge
 *   catalog/index.json                    generated; what the apps download
 *
 * Every package must verify (signature + RTN1 CRC + manifest consistency);
 * the index must match the packages byte for byte.
 */
import { createHash } from "node:crypto";
import { existsSync, readdirSync, readFileSync, statSync } from "node:fs";
import { join, relative } from "node:path";
import {
  type CadjPackage,
  type RoutineManifest,
  SAFETY_TIERS,
  type SafetyTier,
  type VerifiedPackage,
  verifyPackage,
} from "./package.ts";
import { FLAG } from "./routine.ts";

export interface CatalogEntry {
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
  safety_tier: SafetyTier;
  author: string;
  author_key: string;
  verified: boolean;
  created: string;
  sha256: string;
  size: number;
}

export interface CatalogIndex {
  format: "canadjust-catalog/1";
  count: number;
  routines: CatalogEntry[];
}

function walk(dir: string): string[] {
  const out: string[] = [];
  for (const n of readdirSync(dir)) {
    const p = join(dir, n);
    if (statSync(p).isDirectory()) out.push(...walk(p));
    else if (n.endsWith(".cadj")) out.push(p);
  }
  return out.sort();
}

const BRAKE_EPB_RE = /\b(brake|bleed|epb|parking\s+brake)\b/i;

export function isBrakeOrEpbRoutine(m: RoutineManifest): boolean {
  if (m.system === "ABS" || (m.system as string) === "EPB") return true;
  if (BRAKE_EPB_RE.test(m.name)) return true;
  if (m.tags?.some((t) => /^(abs|epb|brake|bleed)$/i.test(t.trim()))) return true;
  return false;
}

/**
 * Validate a .cadj package against the community catalog security & safety policy:
 *  - Ed25519 author signature + RTN1 CRC + manifest consistency
 *  - Provenance metadata (author, ISO timestamp, description, vehicle scope)
 *  - Safety policy for MODIFIES_VEHICLE and brake/EPB routines (tier, preconditions,
 *    cleanup steps, warning text, and an executable cleanup op in source.steps)
 */
export function validateCatalogPackage(pkg: CadjPackage): VerifiedPackage {
  const v = verifyPackage(pkg);
  const m = v.manifest;

  // Provenance checks
  if (!m.author || m.author.trim().length < 2) {
    throw new Error("provenance: manifest.author must be a non-empty author identifier");
  }
  if (!m.created || Number.isNaN(Date.parse(m.created))) {
    throw new Error("provenance: manifest.created must be a valid ISO-8601 timestamp");
  }
  if (!m.description || m.description.trim().length < 10) {
    throw new Error("manifest.description must explain what the routine does");
  }
  if (!m.make && !m.vin_pattern) {
    throw new Error("manifest needs make or vin_pattern so users know which vehicles it is for");
  }

  // Safety policy checks
  const modifiesVehicle = (m.flags & FLAG.MODIFIES_VEHICLE) !== 0;
  const brakeOrEpb = isBrakeOrEpbRoutine(m);
  const s = m.safety;

  if (s && !SAFETY_TIERS.includes(s.tier)) {
    throw new Error(`safety: invalid safety.tier '${String(s.tier)}'`);
  }

  if (modifiesVehicle || brakeOrEpb) {
    if (!s) {
      throw new Error("safety: MODIFIES_VEHICLE and brake/EPB routines require manifest.safety metadata");
    }
    if (brakeOrEpb && s.tier !== "safety_critical") {
      throw new Error("safety: brake/EPB routines must declare safety.tier = 'safety_critical'");
    }
    if (modifiesVehicle && s.tier === "read_only") {
      throw new Error("safety: MODIFIES_VEHICLE routines cannot declare safety.tier = 'read_only'");
    }
    if (!Array.isArray(s.preconditions) || s.preconditions.length === 0 || s.preconditions.some((p) => typeof p !== "string" || p.trim().length < 5)) {
      throw new Error("safety: manifest.safety.preconditions must be a non-empty list of explicit preconditions");
    }
    if (!Array.isArray(s.cleanup_steps) || s.cleanup_steps.length === 0 || s.cleanup_steps.some((c) => typeof c !== "string" || c.trim().length < 5)) {
      throw new Error("safety: manifest.safety.cleanup_steps must be a non-empty list of explicit cleanup steps");
    }
    if (typeof s.warning !== "string" || s.warning.trim().length < 20) {
      throw new Error("safety: manifest.safety.warning must be human-readable warning text (>= 20 chars)");
    }
    if (!v.source.steps.some((step) => step.op === "cleanup")) {
      throw new Error("safety: MODIFIES_VEHICLE and brake/EPB routines must include a 'cleanup' step in source.steps");
    }
  }

  return v;
}

export function buildIndex(catalogDir: string): { index: CatalogIndex; errors: string[] } {
  const errors: string[] = [];
  let trusted: string[] = [];
  try {
    trusted = (JSON.parse(readFileSync(join(catalogDir, "trusted-keys.json"), "utf8")).keys as { key: string }[]).map((k) => k.key);
  } catch {
    errors.push("trusted-keys.json missing or invalid");
  }
  const routines: CatalogEntry[] = [];
  const seen = new Map<string, string>();
  for (const file of walk(join(catalogDir, "routines"))) {
    const rel = relative(catalogDir, file);
    const raw = readFileSync(file);
    try {
      const pkg = JSON.parse(raw.toString("utf8")) as CadjPackage;
      const v = validateCatalogPackage(pkg);
      const m = v.manifest;
      if (seen.has(m.uuid)) throw new Error(`duplicate uuid (also in ${seen.get(m.uuid)})`);
      seen.set(m.uuid, rel);
      routines.push({
        path: rel,
        uuid: m.uuid,
        name: m.name,
        system: m.system,
        description: m.description,
        make: m.make,
        model: m.model,
        years: m.years,
        vin_pattern: m.vin_pattern,
        flags: m.flags,
        security_access: (m.flags & FLAG.SECURITY_ACCESS) !== 0,
        modifies_vehicle: (m.flags & FLAG.MODIFIES_VEHICLE) !== 0,
        safety_tier: m.safety?.tier ?? "read_only",
        author: m.author,
        author_key: v.authorKey,
        verified: trusted.includes(v.authorKey),
        created: m.created,
        sha256: createHash("sha256").update(raw).digest("hex"),
        size: v.image.length,
      });
    } catch (e) {
      errors.push(`${rel}: ${(e as Error).message}`);
    }
  }
  return { index: { format: "canadjust-catalog/1", count: routines.length, routines }, errors };
}

export const serializeIndex = (i: CatalogIndex) => JSON.stringify(i, null, 2) + "\n";

export function validateCatalog(catalogDir: string): { ok: boolean; index: CatalogIndex; errors: string[] } {
  const { index, errors } = buildIndex(catalogDir);
  const indexFile = join(catalogDir, "index.json");
  if (!existsSync(indexFile) || readFileSync(indexFile, "utf8") !== serializeIndex(index)) {
    errors.push("index.json is missing or out of date: run 'bun can-adjust_app/packages/core/src/cli.ts catalog index catalog'");
  }
  return { ok: errors.length === 0, index, errors };
}
