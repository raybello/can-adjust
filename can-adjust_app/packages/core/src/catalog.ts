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
import { readdirSync, readFileSync, statSync } from "node:fs";
import { join, relative } from "node:path";
import { type CadjPackage, verifyPackage } from "./package.ts";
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
      const v = verifyPackage(pkg);
      const m = v.manifest;
      if (!m.description || m.description.length < 10) throw new Error("manifest.description must explain what the routine does");
      if (!m.make && !m.vin_pattern) throw new Error("manifest needs make or vin_pattern so users know which vehicles it is for");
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
