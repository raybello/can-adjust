#!/usr/bin/env bun
/**
 * Manage `assets/dtc.json` for distributable builds (CADJ-50).
 *
 * Usage:
 *   bun tools/dtc-bundle.ts --status
 *   bun tools/dtc-bundle.ts --strip
 *   bun tools/dtc-bundle.ts --restore
 *   bun tools/dtc-bundle.ts --check-distributable
 */
import { copyFileSync, existsSync, readFileSync, unlinkSync, writeFileSync } from "node:fs";
import { resolve } from "node:path";

const ASSETS_DIR = resolve(import.meta.dir, "../assets");
const DTC_FILE = resolve(ASSETS_DIR, "dtc.json");
const BACKUP_FILE = resolve(ASSETS_DIR, ".dtc.dev-backup.json");

function readEntries(): Record<string, string> {
  if (!existsSync(DTC_FILE)) return {};
  return JSON.parse(readFileSync(DTC_FILE, "utf8")) as Record<string, string>;
}

const arg = process.argv[2] ?? "--status";

if (arg === "--status") {
  const count = Object.keys(readEntries()).length;
  console.log(`assets/dtc.json: ${count} entries (${count === 0 ? "distributable-clean" : "dev-only gist present"})`);
  process.exit(0);
}

if (arg === "--check-distributable") {
  const count = Object.keys(readEntries()).length;
  if (count > 0) {
    console.error(`ERROR: assets/dtc.json contains ${count} dev-only entries. Run "bun run dtc:strip" before distributable builds.`);
    process.exit(1);
  }
  console.log("OK: assets/dtc.json is empty (distributable-clean).");
  process.exit(0);
}

if (arg === "--strip") {
  const count = Object.keys(readEntries()).length;
  if (count > 0 && !existsSync(BACKUP_FILE)) {
    copyFileSync(DTC_FILE, BACKUP_FILE);
  }
  writeFileSync(DTC_FILE, "{}\n", "utf8");
  console.log(`Stripped assets/dtc.json (${count} entries removed; ready for distributable build).`);
  process.exit(0);
}

if (arg === "--restore") {
  if (!existsSync(BACKUP_FILE)) {
    console.error("No backup found at assets/.dtc.dev-backup.json (use `git checkout -- assets/dtc.json` instead).");
    process.exit(1);
  }
  copyFileSync(BACKUP_FILE, DTC_FILE);
  unlinkSync(BACKUP_FILE);
  const count = Object.keys(readEntries()).length;
  console.log(`Restored assets/dtc.json (${count} entries).`);
  process.exit(0);
}

console.error(`Unknown option: ${arg}`);
process.exit(2);
