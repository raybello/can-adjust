#!/usr/bin/env bun
/**
 * canadjust — developer CLI on @canadjust/core (WebSocket transport; use
 * can-adjust_fw/tools/ca_client.py for BLE and USB serial).
 *
 *   bun src/cli.ts --url ws://127.0.0.1:8730/v1 pair
 *   bun src/cli.ts status | vin | dtc | modules | monitor [s] | sim <scenario> | tool <script>
 *   bun src/cli.ts learn <script> <out.json>          record a simulated tool session (LEARN mode)
 *   bun src/cli.ts compile <transcript.json> <name> <system> <out.rtn> [vin-pattern]
 *   bun src/cli.ts push <vin> <file.rtn> | run <vin> <file.rtn>
 *   bun src/cli.ts package <file.rtn> <steps.json> <manifest.json> <author.key> <out.cadj>
 *   bun src/cli.ts catalog check|index <catalog-dir>
 */
import { existsSync, mkdirSync, readFileSync, writeFileSync } from "node:fs";
import { homedir } from "node:os";
import { join } from "node:path";
import { buildIndex, serializeIndex } from "./catalog.ts";
import {
  analyze,
  buildPackage,
  compile,
  decodeBatch,
  DeviceClient,
  type Frame,
  fromHex,
  Mode,
  type Pairing,
  readHeader,
  type RoutineSource,
  type SystemName,
  toHex,
  WsTransport,
} from "./index.ts";

const args = process.argv.slice(2);
let url = "ws://127.0.0.1:8730/v1";
if (args[0] === "--url") {
  url = args[1]!;
  args.splice(0, 2);
}
const [cmd, ...rest] = args;
const dir = join(homedir(), ".canadjust");
const sleep = (ms: number) => new Promise((r) => setTimeout(r, ms));

function savePairing(p: Pairing) {
  mkdirSync(dir, { recursive: true });
  writeFileSync(join(dir, `${p.deviceId}.json`), JSON.stringify({ client_id: toHex(p.clientId), ltk: toHex(p.ltk), device_id: p.deviceId }), { mode: 0o600 });
}

function loadPairing(id: string): Pairing | undefined {
  const f = join(dir, `${id}.json`);
  if (!existsSync(f)) return undefined;
  const j = JSON.parse(readFileSync(f, "utf8"));
  return { clientId: fromHex(j.client_id), ltk: fromHex(j.ltk), deviceId: j.device_id };
}

async function device(): Promise<DeviceClient> {
  const c = new DeviceClient(await WsTransport.connect(url));
  const h = await c.hello("canadjust-cli");
  if (cmd === "pair") {
    const p = await c.pair("canadjust-cli");
    savePairing(p);
    console.log(`paired with ${p.deviceId}`);
    await c.authenticate(p);
    return c;
  }
  const p = loadPairing(h.deviceId);
  if (!p) throw new Error(`not paired with ${h.deviceId}: run 'pair' while its pairing window is open`);
  await c.authenticate(p);
  return c;
}

async function main(): Promise<void> {
  switch (cmd) {
    case "catalog": {
      const { index, errors } = buildIndex(rest[1] ?? "catalog");
      for (const e of errors) console.error(`✗ ${e}`);
      const file = join(rest[1] ?? "catalog", "index.json");
      if (rest[0] === "index") writeFileSync(file, serializeIndex(index));
      else if (!existsSync(file) || readFileSync(file, "utf8") !== serializeIndex(index)) errors.push("index.json is out of date: run 'catalog index'");
      console.log(`${index.count} routine(s), ${errors.length} problem(s)`);
      if (errors.length) process.exit(1);
      return;
    }
    case "compile": {
      const frames = (JSON.parse(readFileSync(rest[0]!, "utf8")) as any[]).map((f) => ({ ...f, data: fromHex(f.data) })) as Frame[];
      const a = analyze(frames);
      a.warnings.forEach((w) => console.warn(`! ${w}`));
      const img = compile({ name: rest[1]!, system: rest[2] as SystemName, vin: rest[4], flags: a.flags, steps: a.steps });
      writeFileSync(rest[3]!, img);
      writeFileSync(rest[3]!.replace(/\.rtn$/, ".steps.json"), JSON.stringify(a.steps, null, 2));
      console.log(`${a.steps.length} steps, ${img.length} bytes -> ${rest[3]}`);
      return;
    }
    case "package": {
      const img = new Uint8Array(readFileSync(rest[0]!));
      const h = readHeader(img);
      const src: RoutineSource = { name: h.name, system: h.system, vin: h.vin, flags: h.flags, steps: JSON.parse(readFileSync(rest[1]!, "utf8")) };
      const meta = JSON.parse(readFileSync(rest[2]!, "utf8"));
      const pkg = buildPackage(img, src, meta, fromHex(readFileSync(rest[3]!, "utf8").trim()));
      writeFileSync(rest[4]!, JSON.stringify(pkg, null, 2) + "\n");
      console.log(`signed package -> ${rest[4]}`);
      return;
    }
  }
  const c = await device();
  try {
    switch (cmd) {
      case "pair":
        break;
      case "status":
        console.log(await c.status());
        break;
      case "term": {
        const arg = rest[0] ?? "status";
        if (arg === "status") {
          console.log(`can2 termination: ${(await c.getCan2Termination()) ? "on" : "off"}`);
        } else if (arg === "on" || arg === "off") {
          const on = await c.setCan2Termination(arg === "on");
          console.log(`can2 termination: ${on ? "on" : "off"}`);
        } else {
          console.error("usage: term [on|off|status]");
          process.exitCode = 2;
        }
        break;
      }
      case "vin":
        console.log((await c.readVin()).vin);
        break;
      case "dtc":
        for (const d of (await c.readDtcs()).dtcs) console.log(`${d.text}  ecu 0x${d.ecu.toString(16)}`);
        break;
      case "modules":
        for (const m of (await c.scanModules()).modules) console.log(`0x${m.txId.toString(16)} -> 0x${m.rxId.toString(16)}`);
        break;
      case "sim":
        console.log((await c.sim({ scenario: rest[0] })).status);
        break;
      case "tool":
        console.log((await c.sim({ toolScript: rest[0] })).status);
        break;
      case "monitor": {
        let n = 0;
        c.on("frames", (b) => (n += b.count));
        c.on("status", (s) => console.log(`mode=${Mode[s.mode]} can1 ${s.buses[0]?.rxFps}/s load ${(s.buses[0]?.loadX10 ?? 0) / 10}% | received ${n}`));
        await c.subscribe({ frames: true });
        await sleep(Number(rest[0] ?? 10) * 1000);
        break;
      }
      case "learn": {
        const frames: Frame[] = [];
        c.on("frames", (b) => b.learn && frames.push(...decodeBatch(b)));
        await c.setMode(Mode.LEARN);
        await c.subscribe({ learn: true });
        await c.sim({ toolScript: rest[0] });
        console.log("recording... (waiting for the scan tool to finish)");
        for (let i = 0; i < 240; i++) {
          await sleep(500);
          if (/tool_done=1/.test((await c.sim()).status) && i > 3) break;
        }
        writeFileSync(rest[1]!, JSON.stringify(frames.map((f) => ({ ...f, data: toHex(f.data) }))));
        console.log(`${frames.length} frames -> ${rest[1]}`);
        break;
      }
      case "push": {
        const img = new Uint8Array(readFileSync(rest[1]!));
        await c.putRoutine(rest[0]!, img);
        console.log(`stored '${readHeader(img).name}' for ${rest[0]}`);
        break;
      }
      case "run": {
        const img = new Uint8Array(readFileSync(rest[1]!));
        let done = false;
        c.on("routine", (e) => {
          console.log(`[${e.progress}%] ${e.text}${e.choices.length ? `  -> answering '${e.choices[0]}'` : ""}`);
          if (e.state === 2) void c.routineInput(0);
          if (e.state >= 3) done = true;
        });
        await c.setMode(Mode.SCANNER);
        await c.readVin();
        await c.runRoutine(rest[0]!, img.slice(12, 28));
        for (let i = 0; i < 1200 && !done; i++) await sleep(500);
        break;
      }
      default:
        console.error(`unknown command '${cmd}'`);
        process.exitCode = 2;
    }
  } finally {
    c.close();
  }
}

main().catch((e) => {
  console.error(`error: ${e.message}`);
  process.exit(1);
});
