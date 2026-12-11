import { describe, expect, test } from "bun:test";
import { existsSync, readFileSync } from "node:fs";
import { resolve } from "node:path";
import {
  DtcDatabase,
  isValidDtcCode,
  normalizeDtcCode,
  parseDtcCsv,
  parseDtcJson,
  parseDtcLibrary,
} from "../src/obd.ts";

describe("DTC code validation and normalization (CADJ-50)", () => {
  test("accepts standard OBD-II and UDS 24-bit codes", () => {
    for (const code of ["P0300", "U0100", "C0035", "B0001", "p0301", "  u0100 ", "B1000-11", "P0A1F-00"]) {
      expect(isValidDtcCode(code)).toBe(true);
    }
    expect(normalizeDtcCode(" p0300 ")).toBe("P0300");
    expect(normalizeDtcCode("b1000-1a")).toBe("B1000-1A");
  });

  test("rejects malformed DTC codes", () => {
    for (const bad of ["", "X0300", "P030", "P03001", "P030G", "P0300-1", "P0300-111", "P0300_11", "12345"]) {
      expect(isValidDtcCode(bad)).toBe(false);
    }
  });
});

describe("User-imported DTC parsers (JSON & CSV)", () => {
  test("parses flat, wrapped, and array JSON dictionaries with validation", () => {
    const flat = parseDtcJson(
      JSON.stringify({
        p0300: "Random/Multiple Cylinder Misfire Detected",
        U0100: "Lost Communication With ECM/PCM A",
        INVALID: "Should be skipped",
        C0035: "   ",
      }),
    );
    expect(flat.imported).toBe(2);
    expect(flat.skipped).toBe(2);
    expect(flat.errors.length).toBe(2);
    expect(flat.entries).toEqual({
      P0300: "Random/Multiple Cylinder Misfire Detected",
      U0100: "Lost Communication With ECM/PCM A",
    });

    const wrapped = parseDtcJson(JSON.stringify({ codes: { C0035: "Left Front Wheel Speed Sensor", B0001: "Driver Frontal Stage 1" } }));
    expect(wrapped.imported).toBe(2);
    expect(wrapped.skipped).toBe(0);
    expect(wrapped.entries.C0035).toBe("Left Front Wheel Speed Sensor");

    const arr = parseDtcJson(
      JSON.stringify([
        { code: "B1000-11", description: "ECU malfunction (short to ground)" },
        { dtc: "P0420", text: "Catalyst System Efficiency Below Threshold" },
        { code: "BAD", description: "nope" },
      ]),
    );
    expect(arr.imported).toBe(2);
    expect(arr.skipped).toBe(1);
    expect(arr.entries["B1000-11"]).toBe("ECU malfunction (short to ground)");
    expect(arr.entries["P0420"]).toBe("Catalyst System Efficiency Below Threshold");

    expect(() => parseDtcJson("{not valid json")).toThrow();
  });

  test("parses CSV dictionaries with headers, BOM, comments, quotes, and CRLF", () => {
    const csv = [
      "\uFEFF# OEM custom DTC table",
      "code,description",
      'P0300,"Random/Multiple Cylinder Misfire, Bank 1/2"',
      'U0100,"Lost Communication With ""ECM/PCM"" A"',
      "c0035,Left Front Wheel Speed Sensor",
      "B0001,Driver Frontal Stage 1 Deployment Control",
      "NO_COMMA_ROW",
      "Z9999,Invalid prefix",
      "",
    ].join("\r\n");

    const res = parseDtcCsv(csv);
    expect(res.imported).toBe(4);
    expect(res.skipped).toBe(2);
    expect(res.errors.length).toBe(2);
    expect(res.entries).toEqual({
      P0300: "Random/Multiple Cylinder Misfire, Bank 1/2",
      U0100: 'Lost Communication With "ECM/PCM" A',
      C0035: "Left Front Wheel Speed Sensor",
      B0001: "Driver Frontal Stage 1 Deployment Control",
    });
  });

  test("parseDtcLibrary auto-detects JSON vs CSV", () => {
    const j = parseDtcLibrary('{"P0300": "Misfire"}');
    expect(j.entries.P0300).toBe("Misfire");
    const c = parseDtcLibrary("code,description\nU0100,Lost comms\n");
    expect(c.entries.U0100).toBe("Lost comms");
  });
});

describe("DtcDatabase overlay precedence, export, clear, and distributable mode", () => {
  test("user definitions override bundled entries with exact > base precedence", () => {
    const db = new DtcDatabase({
      P0300: "Bundled misfire",
      B1000: "Bundled body fault",
      U0100: "Bundled lost comms",
    });

    expect(db.bundledSize).toBe(3);
    expect(db.userSize).toBe(0);
    expect(db.size).toBe(3);
    expect(db.lookup("P0300")).toEqual({ code: "P0300", description: "Bundled misfire", source: "bundled" });
    expect(db.isUserDefined("P0300")).toBe(false);

    // Override existing bundled code: total unique size stays 3
    db.define("p0300", "User custom misfire");
    expect(db.size).toBe(3);
    expect(db.userSize).toBe(1);
    expect(db.lookup("P0300")).toEqual({ code: "P0300", description: "User custom misfire", source: "user" });
    expect(db.isUserDefined("P0300")).toBe(true);

    // Exact UDS failure-type override beats 5-char base code
    db.define("B1000-11", "Short to ground on BCM");
    expect(db.describe("B1000-11")).toBe("Short to ground on BCM");
    expect(db.describe("B1000-12")).toBe("Bundled body fault");

    // Removing user override restores bundled fallback
    expect(db.remove("P0300")).toBe(true);
    expect(db.lookup("P0300")).toEqual({ code: "P0300", description: "Bundled misfire", source: "bundled" });

    // Empty define also removes user override
    db.define("B1000-11", "   ");
    expect(db.describe("B1000-11")).toBe("Bundled body fault");

    // Invalid code throws
    expect(() => db.define("INVALID", "text")).toThrow();
  });

  test("distributable empty-bundle mode works end-to-end with import, export, and clear", () => {
    const db = new DtcDatabase({});
    expect(db.bundledSize).toBe(0);
    expect(db.size).toBe(0);
    expect(db.describe("P0300")).toBeUndefined();

    const imp1 = db.importUserText('code,description\nP0300,"Misfire, multiple"\nU0100,Lost ECM comms\n');
    expect(imp1.imported).toBe(2);
    expect(db.size).toBe(2);
    expect(db.describe("P0300")).toBe("Misfire, multiple");

    // Merge another JSON file without losing earlier user definitions
    const imp2 = db.importUserText(JSON.stringify({ C0035: "LF wheel speed", P0300: "Updated misfire" }));
    expect(imp2.imported).toBe(2);
    expect(db.size).toBe(3);
    expect(db.describe("P0300")).toBe("Updated misfire");
    expect(db.describe("U0100")).toBe("Lost ECM comms");
    expect(db.describe("C0035")).toBe("LF wheel speed");

    // Round-trip JSON and CSV exports
    const jsonExport = db.exportUserJson();
    const csvExport = db.exportUserCsv();

    const fromJson = new DtcDatabase({});
    fromJson.importUserText(jsonExport, { format: "json" });
    expect(fromJson.userDefinitions()).toEqual(db.userDefinitions());

    const fromCsv = new DtcDatabase({});
    fromCsv.importUserText(csvExport, { format: "csv" });
    expect(fromCsv.userDefinitions()).toEqual(db.userDefinitions());

    // Replace mode clears prior user entries
    db.importUser({ B0001: "Only this code" }, { replace: true });
    expect(db.userSize).toBe(1);
    expect(db.describe("P0300")).toBeUndefined();
    expect(db.describe("B0001")).toBe("Only this code");

    // Clear removes all user definitions
    db.clearUser();
    expect(db.userSize).toBe(0);
    expect(db.size).toBe(0);
  });

  test("DTC license provenance notice and distributable env var are present", () => {
    const licensePath = resolve(import.meta.dir, "../../../assets/DTC_LICENSE.md");
    expect(existsSync(licensePath)).toBe(true);
    const license = readFileSync(licensePath, "utf8");
    expect(license).toContain("wzr1337");
    expect(license).toContain("CANADJUST_DISTRIBUTABLE");

    const appJson = JSON.parse(readFileSync(resolve(import.meta.dir, "../../../app/app.json"), "utf8")) as {
      env?: string[];
    };
    expect(appJson.env).toContain("CANADJUST_DISTRIBUTABLE");
  });
});
