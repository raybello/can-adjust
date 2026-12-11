import { describe, expect, test } from "bun:test";
import { resolve } from "node:path";
import {
  checkExactBoundary,
  findForbiddenImports,
  validateExactCommit,
} from "../../../tools/check-exact-boundary.ts";

describe("CADJ-51: Expo Exact pin & @canadjust/core boundary guard", () => {
  test("accepts valid 40-char lowercase SHA and rejects branches/short SHAs", () => {
    expect(validateExactCommit("7fda4e5a750ffbb2923437c8bae5670cbfdffac2\n")).toBeNull();
    expect(validateExactCommit("main")).not.toBeNull();
    expect(validateExactCommit("7fda4e5a")).not.toBeNull();
    expect(validateExactCommit("7FDA4E5A750FFBB2923437C8BAE5670CBFDFFAC2")).not.toBeNull();
  });

  test("flags forbidden @exact/*, react, and app/ imports in @canadjust/core", () => {
    const clean = `import { sha256 } from "@noble/hashes/sha2.js";\nexport const x = 1;\n`;
    expect(findForbiddenImports(clean, "ok.ts")).toEqual([]);

    const dirty = [
      `import { serialStatus } from "@exact/serial";`,
      `import React from "react";`,
      `const m = await import("../../../app/src/hub.ts");`,
    ].join("\n");
    const errs = findForbiddenImports(dirty, "bad.ts");
    expect(errs.length).toBe(3);
    expect(errs[0]).toContain("@exact/serial");
    expect(errs[1]).toContain("react");
    expect(errs[2]).toContain("../../../app/src/hub.ts");
  });

  test("repository passes full Exact pin & boundary audit", () => {
    const appRoot = resolve(import.meta.dir, "..", "..", "..");
    const res = checkExactBoundary(appRoot);
    expect(res.errors).toEqual([]);
    expect(res.ok).toBe(true);
    expect(res.exactCommit.length).toBe(40);
    expect(res.coreFilesChecked).toBeGreaterThanOrEqual(10);
  });
});
