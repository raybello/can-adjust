import { describe, expect, test } from "bun:test";
import { existsSync, readFileSync } from "node:fs";
import { resolve } from "node:path";
import { CString, dlopen, FFIType } from "bun:ffi";

const BLE_DIR = resolve(import.meta.dir, "../../../native/ble-desktop");

function findBuiltCdylib(): string | null {
  const ext = process.platform === "darwin" ? "dylib" : process.platform === "win32" ? "dll" : "so";
  const prefix = process.platform === "win32" ? "" : "lib";
  const filename = `${prefix}canadjust_ble.${ext}`;

  const distManifest = resolve(BLE_DIR, "dist/package/manifest.json");
  if (existsSync(distManifest)) {
    const m = JSON.parse(readFileSync(distManifest, "utf8")) as { target?: string; artifact?: string };
    if (m.target && m.artifact) {
      const p = resolve(BLE_DIR, "dist/libraries", m.target, m.artifact);
      if (existsSync(p)) return p;
    }
  }

  const releaseDirect = resolve(BLE_DIR, "target/release", filename);
  if (existsSync(releaseDirect)) return releaseDirect;

  return null;
}

describe("ble-desktop Exact prebuilt shim contract (CADJ-61)", () => {
  test("exact.json declares Exact native prebuilt fields cleanly", () => {
    const exactJson = JSON.parse(readFileSync(resolve(BLE_DIR, "exact.json"), "utf8")) as {
      name: string;
      version: string;
      native: { rust: string; class: string; link: string; library: Record<string, unknown> };
    };
    expect(exactJson.name).toBe("@canadjust/ble-desktop");
    expect(exactJson.native.rust).toBe("shim/lib.rs");
    expect(exactJson.native.class).toBe("CanAdjustBle");
    expect(exactJson.native.link).toBe("canadjust_ble");
    expect(typeof exactJson.native.library).toBe("object");
    expect(existsSync(resolve(BLE_DIR, exactJson.native.rust))).toBe(true);
  });

  test("shim/lib.rs is std + exact_js only and links canadjust_ble C ABI", () => {
    const shim = readFileSync(resolve(BLE_DIR, "shim/lib.rs"), "utf8");
    const imports = [...shim.matchAll(/^\s*use\s+([A-Za-z0-9_]+)/gm)].map((m) => m[1]);
    expect(imports.length).toBeGreaterThan(0);
    for (const crate of imports) {
      expect(["exact_js", "std"]).toContain(crate);
    }
    expect(shim).toContain('#[link(name = "canadjust_ble")]');
    expect(shim).toContain("fn canadjust_ble_abi_version() -> u32;");
    expect(shim).toContain("fn canadjust_ble_call(");
    expect(shim).toContain("fn canadjust_ble_free(");
    expect(shim).toContain("fn canadjust_ble_set_notify(");
    expect(shim).toContain("impl NativeModule for CanAdjustBle");
    expect(shim).toContain("impl Drop for CanAdjustBle");
  });

  test("packaged dist/package/exact.json and FFI contract work against prebuilt cdylib", () => {
    const libPath = findBuiltCdylib();
    if (!libPath) {
      // Skip FFI invocation only if the prebuilt library hasn't been compiled yet.
      return;
    }

    const distExactPath = resolve(BLE_DIR, "dist/package/exact.json");
    if (existsSync(distExactPath)) {
      const distExact = JSON.parse(readFileSync(distExactPath, "utf8")) as {
        native: { link: string; library: Record<string, { url: string; sha256: string }> };
      };
      expect(distExact.native.link).toBe("canadjust_ble");
      const entries = Object.values(distExact.native.library);
      expect(entries.length).toBeGreaterThan(0);
      for (const e of entries) {
        expect(e.url).toMatch(/^(file|https):\/\//);
        expect(e.sha256).toMatch(/^[0-9a-f]{64}$/);
      }
    }

    const lib = dlopen(libPath, {
      canadjust_ble_abi_version: { args: [], returns: FFIType.u32 },
      canadjust_ble_call: { args: [FFIType.cstring], returns: FFIType.ptr },
      canadjust_ble_free: { args: [FFIType.ptr], returns: FFIType.void },
    });

    const callJson = (req: Record<string, unknown>) => {
      const buf = Buffer.from(`${JSON.stringify(req)}\0`, "utf8");
      const ptr = lib.symbols.canadjust_ble_call(buf);
      expect(ptr).not.toBeNull();
      const text = new CString(ptr!).toString();
      lib.symbols.canadjust_ble_free(ptr);
      return JSON.parse(text) as { ok?: Record<string, unknown>; error?: string };
    };

    try {
      expect(lib.symbols.canadjust_ble_abi_version()).toBe(1);

      const st = callJson({ op: "state" });
      expect(st.error).toBeUndefined();
      expect(st.ok?.link).toBe("idle");
      expect(st.ok?.scanning).toBe(false);
      expect(st.ok?.mtu).toBe(247);
      expect(st.ok?.txQueued).toBe(0);

      const devs = callJson({ op: "devices" });
      expect(Array.isArray(devs.ok?.devices)).toBe(true);

      const rd = callJson({ op: "read" });
      expect(rd.ok?.data).toBe("");

      const wr = callJson({ op: "write", data: ["AA=="] });
      expect(wr.error).toBe("not connected");

      const bad = callJson({ op: "no_such_op" });
      expect(bad.error).toContain("unknown op no_such_op");

      const disc = callJson({ op: "disconnect" });
      expect(disc.ok?.link).toBe("idle");
    } finally {
      lib.close();
    }
  });
});
