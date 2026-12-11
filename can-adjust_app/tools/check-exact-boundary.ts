#!/usr/bin/env bun
/**
 * R1 / CADJ-51 mitigation guard:
 * 1. Verifies `app/EXACT_COMMIT` is pinned to a full 40-char lowercase Git SHA.
 * 2. Verifies `@canadjust/core` stays 100% framework-free (no `@exact/*`, React,
 *    or `app/` imports anywhere under `packages/core/src`).
 * 3. Verifies desktop BLE prebuilt metadata & scripts exist for Linux/Windows.
 */
import { existsSync, readdirSync, readFileSync, statSync } from "node:fs";
import { join, relative, resolve } from "node:path";

const SHA40_RE = /^[0-9a-f]{40}$/;
const IMPORT_RE = /(?:^|\n)\s*(?:import|export)\s+(?:[^"'`]*?\s+from\s+)?["']([^"']+)["']/g;
const DYNAMIC_IMPORT_RE = /\bimport\s*\(\s*["']([^"']+)["']\s*\)/g;

const FORBIDDEN_PREFIXES = ["@exact/", "exact", "react", "react-native", "expo"];

export interface BoundaryResult {
  ok: boolean;
  exactCommit: string;
  coreFilesChecked: number;
  errors: string[];
}

export function validateExactCommit(raw: string): string | null {
  const trimmed = raw.trim();
  if (!SHA40_RE.test(trimmed)) {
    return `EXACT_COMMIT must be a 40-char lowercase hex SHA; got "${trimmed}"`;
  }
  return null;
}

export function findForbiddenImports(source: string, fileLabel: string): string[] {
  const hits: string[] = [];
  for (const re of [IMPORT_RE, DYNAMIC_IMPORT_RE]) {
    re.lastIndex = 0;
    let m: RegExpExecArray | null;
    while ((m = re.exec(source)) !== null) {
      const spec = m[1]!;
      const isForbidden =
        FORBIDDEN_PREFIXES.some((p) => spec === p || spec.startsWith(p.endsWith("/") ? p : `${p}/`)) ||
        spec.includes("/app/") ||
        spec.startsWith("../../../app");
      if (isForbidden) {
        hits.push(`${fileLabel}: forbidden framework/app import "${spec}"`);
      }
    }
  }
  return hits;
}

function walkTs(dir: string, out: string[] = []): string[] {
  for (const name of readdirSync(dir)) {
    const full = join(dir, name);
    const st = statSync(full);
    if (st.isDirectory()) walkTs(full, out);
    else if (name.endsWith(".ts") || name.endsWith(".tsx")) out.push(full);
  }
  return out;
}

export function checkExactBoundary(appRoot: string): BoundaryResult {
  const errors: string[] = [];
  const pinPath = join(appRoot, "app", "EXACT_COMMIT");
  let exactCommit = "";

  if (!existsSync(pinPath)) {
    errors.push(`Missing Exact commit pin file: ${pinPath}`);
  } else {
    exactCommit = readFileSync(pinPath, "utf8").trim();
    const pinErr = validateExactCommit(exactCommit);
    if (pinErr) errors.push(pinErr);
  }

  const coreSrc = join(appRoot, "packages", "core", "src");
  const coreFiles = existsSync(coreSrc) ? walkTs(coreSrc) : [];
  if (coreFiles.length === 0) {
    errors.push(`No TypeScript sources found under ${coreSrc}`);
  }
  for (const f of coreFiles) {
    const rel = relative(appRoot, f);
    errors.push(...findForbiddenImports(readFileSync(f, "utf8"), rel));
  }

  const requiredDesktopFiles = [
    join(appRoot, "native", "ble-desktop", "exact.json"),
    join(appRoot, "native", "ble-desktop", "scripts", "build-prebuilt.sh"),
    join(appRoot, "native", "ble-desktop", "scripts", "build-prebuilt.ps1"),
  ];
  for (const req of requiredDesktopFiles) {
    if (!existsSync(req)) errors.push(`Missing desktop BLE prebuilt asset: ${relative(appRoot, req)}`);
  }

  return {
    ok: errors.length === 0,
    exactCommit,
    coreFilesChecked: coreFiles.length,
    errors,
  };
}

if (import.meta.main) {
  const appRoot = resolve(import.meta.dir, "..");
  const res = checkExactBoundary(appRoot);
  if (!res.ok) {
    console.error("Exact boundary check FAILED (CADJ-51):");
    for (const e of res.errors) console.error(`  - ${e}`);
    process.exit(1);
  }
  console.log(
    `Exact boundary check OK (CADJ-51): pin=${res.exactCommit.slice(0, 12)}, ` +
      `${res.coreFilesChecked} @canadjust/core files verified framework-free, desktop prebuilt scripts present.`,
  );
}
