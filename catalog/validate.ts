#!/usr/bin/env bun
/**
 * Community catalog safety policy & integrity validator (CADJ-48).
 *
 * Usage:
 *   bun catalog/validate.ts [catalog-dir]
 *
 * Verifies every .cadj package in the catalog:
 *   - Ed25519 author signature + RTN1 CRC + manifest consistency
 *   - Provenance metadata (author, ISO timestamp, description, vehicle scope)
 *   - Safety policy metadata for MODIFIES_VEHICLE and brake/EPB routines
 *     (safety_tier, preconditions, cleanup_steps, warning, executable cleanup op)
 *   - index.json matches the packages byte-for-byte
 */
import { resolve } from "node:path";
import { validateCatalog } from "../can-adjust_app/packages/core/src/catalog.ts";

const catalogDir = resolve(process.argv[2] ?? import.meta.dir);
const { ok, index, errors } = validateCatalog(catalogDir);

for (const r of index.routines) {
  const badge = r.verified ? "verified" : "community";
  console.log(`✓ ${r.path} [${r.safety_tier}] (${badge}, author: ${r.author})`);
}

if (errors.length > 0) {
  for (const err of errors) {
    console.error(`✗ ${err}`);
  }
  console.error(`\nCatalog validation failed: ${index.count} valid, ${errors.length} error(s).`);
  process.exit(1);
}

console.log(`\nCatalog validation passed: ${index.count} routine(s), 0 errors.`);
if (!ok) process.exit(1);
