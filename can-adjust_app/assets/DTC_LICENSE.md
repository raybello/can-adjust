# DTC Library Provenance & License Notice (CADJ-50 / Q6)

## Status of `assets/dtc.json`

`can-adjust_app/assets/dtc.json` (~3,745 generic OBD-II / SAE J2012 trouble code descriptions) is derived from the public `wzr1337` OBD-II DTC GitHub Gist. That gist carries **no explicit open-source license** (all rights reserved by default under copyright law).

**Policy:**
- `assets/dtc.json` is retained for **local development and internal testing only**.
- It **MUST NOT** be shipped in public, commercial, or app-store distribution builds unless replaced with a verified permissively licensed dataset (e.g. CC0 / MIT / Apache-2.0 / public-domain).

## Distribution Builds (Excluding the Unlicensed Gist)

Two complementary mechanisms ensure clean distribution builds while keeping the app fully functional:

1. **Runtime / build-time flag (`CANADJUST_DISTRIBUTABLE=1`)**
   - Declared in `can-adjust_app/app/app.json` (`"env": ["CANADJUST_REAL_BLE", "CANADJUST_DISTRIBUTABLE"]`).
   - When `CANADJUST_DISTRIBUTABLE=1`, `can-adjust_app/app/src/scanner.ts` initializes `DtcDatabase` with an empty bundled table (`{}`) instead of `assets/dtc.json`.

2. **Stripped-bundle mode (`tools/dtc-bundle.ts`)**
   - To guarantee zero bytes of the unlicensed gist enter a release artifact or JS bundle, strip `assets/dtc.json` to `{}` before packaging:
     ```bash
     cd can-adjust_app
     bun run dtc:strip          # writes {} to assets/dtc.json (saves backup to .dtc.dev-backup.json)
     bun run dtc:check          # exits 0 only if assets/dtc.json is empty ({})
     bun run dtc:restore        # restores local dev backup after packaging
     ```

## User-Imported DTC Libraries

In both development and distributable builds, users can supply their own DTC dictionaries at runtime:
- **Formats supported** by `@canadjust/core` (`parseDtcLibrary`, `parseDtcJson`, `parseDtcCsv`, `DtcDatabase`):
  - **JSON**: flat `{ "P0300": "Random/Multiple Cylinder Misfire Detected" }`, wrapped `{ "codes": { ... } }` / `{ "dtc": { ... } }` / `{ "entries": [...] }`, or array `[ { "code": "P0300", "description": "..." } ]`.
  - **CSV**: `code,description` (RFC 4180 quoting, optional header row, `#` comments, UTF-8 BOM).
- **Code validation**: accepts standard 5-character OBD-II codes (`P0300`, `U0100`, `C0035`, `B0001`) and 24-bit UDS codes with failure-type byte (`B1000-11`).
- **Precedence**: user definitions always override bundled entries (exact UDS code → 5-char base user code → exact bundled → 5-char base bundled).
- **Export / clear**: `DtcDatabase.exportUserJson()`, `DtcDatabase.exportUserCsv()`, `DtcDatabase.remove(code)`, and `DtcDatabase.clearUser()`.
