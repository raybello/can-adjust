import { describe, expect, test } from "bun:test";
import { analyzeModuleScan, classifyRoutineSafety, FLAG } from "../src/index.ts";

describe("CADJ-52: Security Gateway (SGW) detection", () => {
  test("detects SGW when non-OBD modules return NRC 0x33", () => {
    const res = analyzeModuleScan({
      modules: [
        { txId: 0x7e0, rxId: 0x7e8, ext: false, nrc: 0, blocked: false },
        { txId: 0x760, rxId: 0x768, ext: false, nrc: 0x33, blocked: true },
        { txId: 0x726, rxId: 0x72e, ext: false, nrc: 0x33, blocked: false },
      ],
    });
    expect(res.gatewaySuspected).toBe(true);
    expect(res.accessibleCount).toBe(1);
    expect(res.blockedCount).toBe(2);
    expect(res.gatewayNote).toContain("0x33");
  });

  test("suspects SGW when only OBD-II 0x7E0/0x7E8 responds", () => {
    const res = analyzeModuleScan({
      modules: [{ txId: 0x7e0, rxId: 0x7e8, ext: false }],
    });
    expect(res.gatewaySuspected).toBe(true);
    expect(res.accessibleCount).toBe(1);
    expect(res.blockedCount).toBe(0);
    expect(res.gatewayNote).toContain("OBD-II");
  });

  test("distinguishes silent / no-response bus from SGW", () => {
    const res = analyzeModuleScan({ modules: [] });
    expect(res.gatewaySuspected).toBe(false);
    expect(res.accessibleCount).toBe(0);
    expect(res.blockedCount).toBe(0);
    expect(res.gatewayNote).toBe("");
  });

  test("normal vehicle with accessible non-OBD modules does not trigger SGW", () => {
    const res = analyzeModuleScan({
      modules: [
        { txId: 0x7e0, rxId: 0x7e8, ext: false },
        { txId: 0x760, rxId: 0x768, ext: false },
        { txId: 0x726, rxId: 0x72e, ext: false },
      ],
    });
    expect(res.gatewaySuspected).toBe(false);
    expect(res.accessibleCount).toBe(3);
    expect(res.blockedCount).toBe(0);
  });
});

describe("CADJ-53: Safety-critical routine classification", () => {
  test("classifies ABS and EPB/brake routines as safety-critical", () => {
    const abs = classifyRoutineSafety({ name: "Brake bleed", system: "ABS", flags: FLAG.MODIFIES_VEHICLE });
    expect(abs.safetyCritical).toBe(true);
    expect(abs.modifiesVehicle).toBe(true);
    expect(abs.requiresExtraConfirm).toBe(true);
    expect(abs.warning).toContain("0x10 01");

    const epb = classifyRoutineSafety({
      name: "EPB rear caliper service mode",
      system: "OTHER",
      flags: FLAG.MODIFIES_VEHICLE | FLAG.SECURITY_ACCESS,
    });
    expect(epb.safetyCritical).toBe(true);
    expect(epb.securityAccess).toBe(true);
  });

  test("non-brake read-only routine does not require extra safety-critical confirm", () => {
    const read = classifyRoutineSafety({ name: "Read oil life", system: "BCM", flags: 0 });
    expect(read.safetyCritical).toBe(false);
    expect(read.modifiesVehicle).toBe(false);
    expect(read.requiresExtraConfirm).toBe(false);
    expect(read.warning).toBe("");
  });
});
