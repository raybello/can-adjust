/**
 * End-to-end: @canadjust/core <-> can-adjust-sim (the full firmware core with the
 * MCP2518FD emulators, simulated vehicle and scan tool) over a real WebSocket.
 *
 * Covers: hello, pairing, auth, sealed sessions, reconnect with stored keys,
 * status + streams, scanner, LEARN of a scan-tool session through the bridge,
 * compile -> upload -> replay without the tool, SecurityAccess gate, MITM rules,
 * signed OTA, package signing.
 *
 * Requires the host build:  cmake -S can-adjust_fw/host -B can-adjust_fw/build-host && cmake --build ...
 * CA_SIM_BIN overrides the binary path. UPDATE_FIXTURES=1 rewrites test/fixtures in the firmware tree.
 */
import { afterAll, beforeAll, describe, expect, test } from "bun:test";
import { createHash, createSign } from "node:crypto";
import { existsSync, mkdirSync, mkdtempSync, readFileSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join, resolve } from "node:path";
import {
  analyze,
  buildPackage,
  Bus,
  compile,
  decodeBatch,
  DeviceClient,
  DeviceError,
  FLAG,
  type Frame,
  Mode,
  newAuthorKey,
  type Pairing,
  parseMode01,
  readHeader,
  type RoutineEvent,
  RuleAction,
  RuleDir,
  Status,
  verifyPackage,
  WsTransport,
} from "../src/index.ts";

const FW = resolve(import.meta.dir, "../../../../can-adjust_fw");
const BIN = process.env.CA_SIM_BIN ?? join(FW, "build-host/can-adjust-sim");
const PORT = 20000 + Math.floor(Math.random() * 20000);
const URL = `ws://127.0.0.1:${PORT}/v1`;
let sim: ReturnType<typeof Bun.spawn> | undefined;
let pairing: Pairing;
let c: DeviceClient;

const sleep = (ms: number) => new Promise((r) => setTimeout(r, ms));
const simState = async (key: string) => Number(new RegExp(`${key}=(-?\\d+)`).exec((await c.sim()).status)?.[1]);

async function connect(): Promise<DeviceClient> {
  for (let i = 0; i < 50; i++) {
    try {
      return new DeviceClient(await WsTransport.connect(URL, 1000));
    } catch {
      await sleep(100);
    }
  }
  throw new Error("simulator did not start");
}

beforeAll(async () => {
  if (!existsSync(BIN)) throw new Error(`simulator not built: ${BIN}`);
  const data = mkdtempSync(join(tmpdir(), "ca-e2e-"));
  sim = Bun.spawn([BIN, "--scenario", "tool_idle", "--port", String(PORT), "--data", data, "--quiet"], { stdin: "pipe", stdout: "ignore", stderr: "inherit" });
  c = await connect();
});

afterAll(() => {
  c?.close();
  sim?.kill();
});

describe("session", () => {
  test("hello on a fresh device: pairing is open", async () => {
    const h = await c.hello("e2e");
    expect(h.protocolVersion).toBe(1);
    expect(h.pairingOpen).toBe(true);
    expect(h.paired).toBe(false);
    expect(h.sim).toBe(true);
  });

  test("requests before authentication are refused", async () => {
    await expect(c.status()).rejects.toMatchObject({ status: Status.ERR_AUTH });
  });

  test("pair + authenticate", async () => {
    pairing = await c.pair("e2e-runner");
    expect(pairing.deviceId).toMatch(/^CA-/);
    await c.authenticate(pairing);
    const s = await c.status();
    expect(s.sim).toBe(true);
    expect(s.pairingOpen).toBe(false); // first-boot window closes after the first pairing
  });

  test("reconnect with the stored pairing key", async () => {
    c.close();
    c = await connect();
    await c.authenticate(pairing);
    expect((await c.status()).buses).toHaveLength(2);
  });

  test("a stranger cannot pair while the window is closed", async () => {
    const other = await connect();
    await expect(other.pair("intruder")).rejects.toMatchObject({ status: Status.ERR_NOT_PAIRING });
    other.close();
  });
});

describe("streams + scanner", () => {
  test("frames, id stats and status events", async () => {
    let frames = 0,
      stats = 0,
      status = 0;
    const offs = [c.on("frames", (b) => (frames += b.count)), c.on("idStats", (s) => (stats += s.stats.length)), c.on("status", () => status++)];
    await c.subscribe({ frames: true, idStats: true, statsHz: 10 });
    await sleep(1500);
    offs.forEach((o) => o());
    await c.subscribe({});
    expect(frames).toBeGreaterThan(1000);
    expect(stats).toBeGreaterThanOrEqual(56);
    expect(status).toBeGreaterThanOrEqual(1);
  });

  test("VIN, DTCs, readiness, live PIDs, module scan", async () => {
    expect((await c.readVin()).vin).toBe("1HGCM82633ASIM001");
    const d = await c.readDtcs();
    expect(d.dtcs.map((x) => x.text)).toEqual(["P0301", "P0420"]);
    const r = await c.readReadiness();
    expect(r.responses.length).toBeGreaterThanOrEqual(1);
    let rpm = 0;
    const off = c.on("signals", (s) => {
      for (const x of s.responses) {
        const v = parseMode01(x.data).get(0x0c);
        if (v) rpm = ((v[0]! << 8) | v[1]!) / 4;
      }
    });
    await c.pollPids([0x0c, 0x0d], 200);
    await sleep(800);
    await c.pollPids([], 200);
    off();
    expect(rpm).toBeGreaterThan(600);
    const m = await c.scanModules();
    expect(m.modules.map((x) => x.txId).sort()).toEqual([0x726, 0x737, 0x752, 0x760, 0x7e0, 0x7e1]);
  });
});

async function learn(script: string): Promise<Frame[]> {
  const frames: Frame[] = [];
  const off = c.on("frames", (b) => b.learn && frames.push(...decodeBatch(b)));
  await c.setMode(Mode.LEARN);
  await c.subscribe({ learn: true });
  await c.sim({ toolScript: script });
  await sleep(1500);
  for (let i = 0; i < 120 && (await simState("tool_done")) !== 1; i++) await sleep(500);
  expect(await simState("tool_result")).toBe(0);
  await sleep(300);
  off();
  await c.subscribe({});
  return frames;
}

async function runToEnd(vin: string, uuid: Uint8Array): Promise<RoutineEvent> {
  const events: RoutineEvent[] = [];
  const off = c.on("routine", (e) => {
    events.push(e);
    if (e.state === 2) void c.routineInput(0); // answer prompts with the first choice
  });
  await c.runRoutine(vin, uuid);
  for (let i = 0; i < 240 && !events.some((e) => e.state >= 3); i++) await sleep(250);
  off();
  return events.find((e) => e.state >= 3)!;
}

describe("learn -> compile -> replay", () => {
  const VIN = "1HGCM82633ASIM001";
  let image: Uint8Array;
  let transcript: Frame[];

  test("learn the ABS brake-bleed procedure from the scan tool", async () => {
    transcript = await learn("brake_bleed");
    expect(transcript.length).toBeGreaterThan(30);
    expect(await simState("bleed_mask")).toBe(15); // the tool really bled the brakes through the bridge
  }, 90000);

  test("analyze + compile", () => {
    const a = analyze(transcript);
    expect(a.steps.filter((s) => s.op === "poll")).toHaveLength(4);
    expect(a.steps.some((s) => s.op === "tp_start")).toBe(true);
    expect(a.flags & FLAG.SECURITY_ACCESS).toBe(0);
    image = compile({ name: "ABS brake bleed", system: "ABS", vin: "1HGCM826*", flags: a.flags, steps: a.steps });
    expect(readHeader(image).name).toBe("ABS brake bleed");
    if (process.env.UPDATE_FIXTURES) {
      mkdirSync(join(FW, "test/fixtures"), { recursive: true });
      writeFileSync(join(FW, "test/fixtures/brake_bleed.rtn"), image);
      writeFileSync(join(FW, "test/fixtures/brake_bleed.steps.json"), JSON.stringify(a.steps, null, 2));
    }
  });

  test("upload, list, read back", async () => {
    await c.putRoutine(VIN, image);
    const list = await c.routines(VIN);
    expect(list.routines.map((r) => r.name)).toContain("ABS brake bleed");
    expect(await c.getRoutine(VIN, image.slice(12, 28))).toEqual(image);
  });

  test("replay on a fresh vehicle without the scan tool", async () => {
    await c.sim({ scenario: "idle" }); // new car (bleed_mask=0), no tool
    await sleep(500);
    expect(await simState("bleed_mask")).toBe(0);
    await c.setMode(Mode.SCANNER); // scan tool unplugged: device becomes the tester
    await c.readVin();
    const end = await runToEnd(VIN, image.slice(12, 28));
    expect(end.result).toBe(0);
    expect(end.state).toBe(3);
    expect(await simState("bleed_mask")).toBe(15);
  }, 120000);

  test("procedures needing SecurityAccess stop with a clear reason", async () => {
    await c.sim({ scenario: "tool_idle" });
    await sleep(300);
    const t = await learn("epb_service");
    const a = analyze(t);
    expect(a.flags & FLAG.SECURITY_ACCESS).toBeTruthy();
    const img = compile({ name: "EPB service mode", system: "BODY", flags: a.flags, steps: a.steps });
    await c.putRoutine(VIN, img);
    await c.sim({ scenario: "idle" });
    await sleep(500);
    await c.setMode(Mode.SCANNER);
    const end = await runToEnd(VIN, img.slice(12, 28));
    expect(end.result).toBe(3); // RTN_RES_SECURITY
    expect(end.text).toContain("0x27");
    expect(await simState("epb_service")).toBe(0);
  }, 120000);

  test("routine packages are signed and verifiable", () => {
    const a = analyze(transcript);
    const src = { name: "ABS brake bleed", system: "ABS" as const, vin: "1HGCM826*", flags: a.flags, steps: a.steps };
    const key = newAuthorKey();
    const p = buildPackage(image, src, { description: "Bleeds all four calipers (LF, RF, LR, RR)", author: "e2e", make: "Simulated", years: "2026" }, key.secret);
    expect(verifyPackage(p).manifest.system).toBe("ABS");
  });
});

describe("man-in-the-middle rules", () => {
  test("block clear-DTC requests from the scan tool", async () => {
    await c.sim({ scenario: "tool_idle" });
    await sleep(300);
    await c.setRules({
      defaultAction: RuleAction.RULE_PASS,
      rules: [
        { id: 1, dir: RuleDir.DIR_T2V, action: RuleAction.RULE_BLOCK, enabled: true, matchPayload: true, isotpOffset: true, payloadValue: 0x04, payloadMask: 0xff, label: "block OBD clear" } as any,
        { id: 2, dir: RuleDir.DIR_T2V, action: RuleAction.RULE_BLOCK, enabled: true, matchPayload: true, isotpOffset: true, payloadValue: 0x14, payloadMask: 0xff, label: "block UDS clear" } as any,
      ],
    });
    await c.setMode(Mode.PASS_THROUGH);
    await c.sim({ toolScript: "clear_dtcs" });
    await sleep(1000);
    for (let i = 0; i < 40 && (await simState("tool_done")) !== 1; i++) await sleep(250);
    expect(await simState("mil")).toBe(1);
    // the UDS clear (0x14) follows the functional clear's 200 ms collection window: wait for it
    let r = await c.rules();
    for (let i = 0; i < 20 && !r.rules.every((x) => x.hits > 0); i++) {
      await sleep(250);
      r = await c.rules();
    }
    expect(r.rules.map((x) => `${x.label}:${x.hits > 0}`)).toEqual(["block OBD clear:true", "block UDS clear:true"]);
    await c.setRules({ defaultAction: RuleAction.RULE_PASS, rules: [] });
  }, 30000);
});

describe("configuration", () => {
  test("bus config + auto-baud", async () => {
    const cfg = await c.busConfig();
    expect(cfg.buses[0]!.nominalBps).toBe(500000);
    const r = await c.autoBaud(Bus.VEHICLE);
    expect(r.found).toBe(true);
    expect(r.nominalBps).toBe(500000);
  }, 20000);

  test("CAN2 switchable 120-ohm termination default-on and runtime toggle", async () => {
    expect(await c.getCan2Termination()).toBe(true);
    expect(await c.setCan2Termination(false)).toBe(false);
    expect(await c.getCan2Termination()).toBe(false);
    expect(await c.setCan2Termination(true)).toBe(true);
    expect(await c.getCan2Termination()).toBe(true);
  }, 15000);

  test("profile + encrypted Wi-Fi credentials", async () => {
    await c.setProfile(2 /* BT only */);
    await expect(c.addWifi("HomeNetwork", "secret-pass")).rejects.toBeInstanceOf(DeviceError);
    await c.setProfile(1 /* connected */);
    await c.addWifi("HomeNetwork", "secret-pass", 2);
    expect((await c.listWifi()).nets.map((n) => n.ssid)).toEqual(["HomeNetwork"]);
  });
});

describe("OTA", () => {
  function signed(image: Uint8Array) {
    const sha = createHash("sha256").update(image).digest();
    const sig = createSign("SHA256").update(image).sign(readFileSync(join(FW, "keys/dev_ota_private.pem")));
    return { sha: new Uint8Array(sha), sig: new Uint8Array(sig) };
  }

  test("signed image is accepted", async () => {
    const img = Uint8Array.from({ length: 50000 }, (_, i) => (i * 7) & 0xff);
    const { sha, sig } = signed(img);
    const r = await c.otaPush(img, sha, sig, "0.0.0-test");
    expect(r.state).toBe(3);
  }, 60000);

  test("tampered image is rejected", async () => {
    const img = Uint8Array.from({ length: 5000 }, (_, i) => i & 0xff);
    const { sha, sig } = signed(img);
    const bad = img.slice();
    bad[10] ^= 1;
    const bsha = new Uint8Array(createHash("sha256").update(bad).digest());
    await expect(c.otaPush(bad, bsha, sig, "evil")).rejects.toMatchObject({ status: Status.ERR_AUTH });
    void sha;
  }, 60000);
});
