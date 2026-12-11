/**
 * DeviceClient: request/response + events over any Transport, with pairing,
 * authentication and record sealing. Framework-free (used by the CLI, tests,
 * and the Exact apps).
 */
import { create, fromBinary, type MessageInitShape, toBinary } from "@bufbuild/protobuf";
import {
  type BusConfig,
  DeviceMsgSchema,
  type Event,
  HostMsgSchema,
  type HostMsg,
  Mode,
  type Response,
  Status,
  type RuleSet,
  Bus,
  Profile,
} from "./gen/canadjust_pb.ts";
import { pairBegin, pairFinish, type Pairing, type PairState, randomBytes, REC_PLAIN, REC_SEALED, Session } from "./session.ts";
import type { RecordTransport } from "./transport.ts";

export * from "./gen/canadjust_pb.ts";

export const PROTOCOL_VERSION = 1;

/** H1/Q1 switchable 120-ohm CAN2 (scan-tool side) termination model helpers. */
export interface Can2TerminationConfig {
  bus: Bus;
  nominalBps: number;
  dataBps?: number;
  fd?: boolean;
  autoBaud?: boolean;
  termination: boolean;
}

export function getCan2TerminationState(configs: readonly BusConfig[]): boolean {
  const tool = configs.find((c) => c.bus === Bus.TOOL);
  return tool ? Boolean(tool.termination) : true;
}

export function buildCan2TerminationConfig(configs: readonly BusConfig[], enable: boolean): Can2TerminationConfig {
  const tool = configs.find((c) => c.bus === Bus.TOOL);
  return {
    bus: Bus.TOOL,
    nominalBps: tool?.nominalBps || 500000,
    dataBps: tool?.dataBps || (tool?.fd ? 2000000 : tool?.nominalBps || 500000),
    fd: tool?.fd ?? false,
    autoBaud: tool?.autoBaud ?? true,
    termination: enable,
  };
}

export class DeviceError extends Error {
  constructor(
    readonly status: Status,
    message: string,
  ) {
    super(message || Status[status] || `status ${status}`);
  }
}

type Body = NonNullable<MessageInitShape<typeof HostMsgSchema>["body"]> & { case: NonNullable<HostMsg["body"]["case"]> };
type EventCase = NonNullable<Event["body"]["case"]>;
type EventValue<C extends EventCase> = Extract<Event["body"], { case: C }>["value"];

export class DeviceClient {
  private nextId = 1;
  private session?: Session;
  private pending = new Map<number, { resolve: (r: Response) => void; reject: (e: Error) => void; timer?: ReturnType<typeof setTimeout>; deadline: number; what: string }>();
  private listeners = new Map<string, Set<(v: any) => void>>();
  private closed = false;

  constructor(readonly transport: RecordTransport) {
    transport.onRecord((r) => this.onRecord(r));
    transport.onClose((reason) => {
      this.closed = true;
      for (const p of this.pending.values()) {
        if (p.timer !== undefined) clearTimeout(p.timer);
        p.reject(new Error(`connection closed: ${reason ?? ""}`));
      }
      this.pending.clear();
      this.emit("close", reason);
    });
  }

  get authenticated(): boolean {
    return !!this.session;
  }

  /* ------------------------------------------------------------ plumbing */
  on<C extends EventCase>(event: C, cb: (v: EventValue<C>) => void): () => void;
  on(event: "close", cb: (reason?: string) => void): () => void;
  on(event: string, cb: (v: any) => void): () => void {
    if (!this.listeners.has(event)) this.listeners.set(event, new Set());
    this.listeners.get(event)!.add(cb);
    return () => this.listeners.get(event)!.delete(cb);
  }

  private emit(event: string, v: unknown): void {
    for (const cb of this.listeners.get(event) ?? []) cb(v);
  }

  private onRecord(rec: Uint8Array): void {
    let pb: Uint8Array;
    try {
      if (rec[0] === REC_PLAIN) pb = rec.subarray(1);
      else if (rec[0] === REC_SEALED && this.session) pb = this.session.open(rec);
      else return;
    } catch (e) {
      this.emit("error", e);
      return;
    }
    const msg = fromBinary(DeviceMsgSchema, pb);
    if (msg.m.case === "rsp") {
      const p = this.pending.get(msg.m.value.id);
      if (p) {
        this.pending.delete(msg.m.value.id);
        if (p.timer !== undefined) clearTimeout(p.timer);
        p.resolve(msg.m.value);
      }
    } else if (msg.m.case === "evt" && msg.m.value.body.case) {
      this.emit(msg.m.value.body.case, msg.m.value.body.value);
    }
  }

  /** Send a request; resolves with the Response, rejects with DeviceError when status != OK. */
  async request(body: Body, timeoutMs = 10000, allowError = false): Promise<Response> {
    if (this.closed) throw new Error("connection closed");
    const id = this.nextId++;
    const pb = toBinary(HostMsgSchema, create(HostMsgSchema, { id, body }));
    const plain = body.case === "hello" || body.case === "pairStart" || body.case === "authBegin" || body.case === "authProof";
    let rec: Uint8Array;
    if (plain || !this.session) {
      rec = new Uint8Array(pb.length + 1);
      rec[0] = REC_PLAIN;
      rec.set(pb, 1);
    } else {
      rec = this.session.seal(pb);
    }
    const rsp = await new Promise<Response>((resolve, reject) => {
      // Hosts without ambient timers (Exact data modules outside an answer) refuse
      // setTimeout; there `tick()` enforces the deadline instead.
      let timer: ReturnType<typeof setTimeout> | undefined;
      try {
        timer = setTimeout(() => this.expire(id), timeoutMs);
      } catch {
        timer = undefined;
      }
      this.pending.set(id, { resolve, reject, timer, deadline: Date.now() + timeoutMs, what: body.case });
      this.transport.send(rec);
    });
    if (rsp.status !== Status.OK && !allowError) throw new DeviceError(rsp.status, rsp.error);
    return rsp;
  }

  private expire(id: number): void {
    const p = this.pending.get(id);
    if (!p) return;
    this.pending.delete(id);
    if (p.timer !== undefined) clearTimeout(p.timer);
    p.reject(new Error(`timeout waiting for ${p.what}`));
  }

  /** Reject requests whose deadline passed (for hosts where setTimeout is unavailable). */
  tick(now = Date.now()): void {
    for (const [id, p] of this.pending) if (now >= p.deadline) this.expire(id);
  }

  /** Requests still waiting for a response. */
  get inFlight(): number {
    return this.pending.size;
  }

  private async body<C extends NonNullable<Response["body"]["case"]>>(
    req: Body,
    expect: C,
    timeoutMs?: number,
  ): Promise<Extract<Response["body"], { case: C }>["value"]> {
    const r = await this.request(req, timeoutMs);
    if (r.body.case !== expect) throw new Error(`unexpected response ${r.body.case} (wanted ${expect})`);
    return r.body.value as any;
  }

  close(): void {
    this.transport.close();
  }

  /* ------------------------------------------------------------ session */
  hello(clientName = "canadjust-core") {
    return this.body({ case: "hello", value: { protocolVersion: PROTOCOL_VERSION, clientName } }, "hello");
  }

  /** Pair with the device (its pairing window must be open: first boot, or BOOT button held 3 s). */
  /** `st` may be drawn ahead (hosts that only allow randomness at certain moments). */
  async pair(clientName: string, st: PairState = pairBegin()): Promise<Pairing> {
    const r = await this.body({ case: "pairStart", value: { clientId: st.clientId, clientPub: st.pub, clientName } }, "pair");
    return pairFinish(st, r.devicePub, r.confirm, r.deviceId);
  }

  async authenticate(p: Pairing, cn: Uint8Array = randomBytes(16)): Promise<void> {
    const ch = await this.body({ case: "authBegin", value: { clientId: p.clientId, clientNonce: cn } }, "authChallenge");
    const proof = Session.proof(p.ltk, cn, ch.deviceNonce);
    const ok = await this.body({ case: "authProof", value: { mac: proof } }, "authOk");
    this.session = Session.establish(p.ltk, cn, ch.deviceNonce, ok.mac);
  }

  /* ------------------------------------------------------------ device */
  status() {
    return this.body({ case: "getStatus", value: {} }, "statusRsp");
  }
  setTime(unixMs = Date.now()) {
    return this.request({ case: "setTime", value: { unixMs: BigInt(unixMs) } });
  }
  openPairing(seconds = 120) {
    return this.request({ case: "openPairing", value: { seconds } });
  }
  clients() {
    return this.body({ case: "listClients", value: {} }, "clients");
  }
  revoke(clientId: Uint8Array) {
    return this.request({ case: "revokeClient", value: { clientId } });
  }
  setProfile(profile: Profile) {
    return this.request({ case: "setProfile", value: { profile } });
  }
  scanWifi() {
    return this.body({ case: "scanWifi", value: {} }, "wifiNets", 15000);
  }
  listWifi() {
    return this.body({ case: "listWifi", value: {} }, "wifiNets");
  }
  addWifi(ssid: string, psk: string, priority = 0) {
    return this.request({ case: "addWifi", value: { ssid, psk, priority } });
  }
  forgetWifi(ssid: string) {
    return this.request({ case: "forgetWifi", value: { ssid } });
  }
  reboot() {
    return this.request({ case: "reboot", value: {} });
  }

  /* ------------------------------------------------------------ bus / mode / rules */
  busConfig() {
    return this.body({ case: "getBusConfig", value: {} }, "busConfigs");
  }
  setBusConfig(config: { bus: Bus; nominalBps: number; dataBps?: number; fd?: boolean; autoBaud?: boolean; termination?: boolean }) {
    return this.request({ case: "setBusConfig", value: { config } });
  }
  async getCan2Termination(): Promise<boolean> {
    const cfgs = await this.busConfig();
    return getCan2TerminationState(cfgs.buses);
  }
  async setCan2Termination(enable: boolean): Promise<boolean> {
    const cfgs = await this.busConfig();
    await this.setBusConfig(buildCan2TerminationConfig(cfgs.buses, enable));
    return this.getCan2Termination();
  }
  setAutoPass(autoPass: boolean) {
    return this.request({ case: "setBusConfig", value: { setAutoPass: true, autoPass } });
  }
  autoBaud(bus: Bus) {
    return this.body({ case: "autoBaud", value: { bus } }, "autoBaud", 15000);
  }
  setMode(mode: Mode) {
    return this.request({ case: "setMode", value: { mode } });
  }
  rules() {
    return this.body({ case: "getRules", value: {} }, "rules");
  }
  setRules(rs: Partial<RuleSet>) {
    return this.request({ case: "setRules", value: rs as any });
  }
  subscribe(opts: { frames?: boolean; idStats?: boolean; statsHz?: number; deviceLog?: boolean; learn?: boolean; busMask?: number; ids?: number[]; maxFps?: number }) {
    return this.request({
      case: "subscribe",
      value: {
        frames: !!opts.frames,
        idStats: !!opts.idStats,
        statsHz: opts.statsHz ?? 10,
        deviceLog: !!opts.deviceLog,
        learn: !!opts.learn,
        filter: { busMask: opts.busMask ?? 0, ids: opts.ids ?? [], maxFps: opts.maxFps ?? 0 },
      },
    });
  }

  /* ------------------------------------------------------------ diagnostics */
  readVin() {
    return this.body({ case: "readVin", value: {} }, "vin", 15000);
  }
  readReadiness() {
    return this.body({ case: "readReadiness", value: {} }, "readiness", 15000);
  }
  readDtcs(opts: { kind?: 0 | 1 | 2; txId?: number; rxId?: number; ext?: boolean } = {}) {
    return this.body({ case: "readDtc", value: { kind: opts.kind ?? 0, txId: opts.txId ?? 0, rxId: opts.rxId ?? 0, ext: !!opts.ext } }, "dtcs", 15000);
  }
  clearDtcs(opts: { txId?: number; rxId?: number; ext?: boolean } = {}) {
    return this.request({ case: "clearDtc", value: { txId: opts.txId ?? 0, rxId: opts.rxId ?? 0, ext: !!opts.ext } }, 15000);
  }
  raw(req: { data: Uint8Array; functional?: boolean; txId?: number; rxId?: number; ext?: boolean; timeoutMs?: number }) {
    return this.body(
      { case: "rawRequest", value: { functional: !!req.functional, ext: !!req.ext, txId: req.txId ?? 0, rxId: req.rxId ?? 0, data: req.data, timeoutMs: req.timeoutMs ?? 0 } },
      "raw",
      Math.max(15000, (req.timeoutMs ?? 0) + 5000),
    );
  }
  scanModules(include29bit = false) {
    return this.body({ case: "scanModules", value: { include29bit } }, "modules", 30000);
  }
  pollPids(pids: number[], intervalMs = 250, txId = 0, ext = false) {
    return this.request({ case: "pollPids", value: { pids: Uint8Array.from(pids), intervalMs, txId, ext } });
  }

  /* ------------------------------------------------------------ routines */
  vehicles() {
    return this.body({ case: "listVehicles", value: {} }, "vehicles");
  }
  routines(vin = "") {
    return this.body({ case: "listRoutines", value: { vin } }, "routines");
  }
  async putRoutine(vin: string, image: Uint8Array, chunk = 1800): Promise<void> {
    const uuid = image.slice(12, 28);
    for (let off = 0; off < image.length; off += chunk) {
      await this.request({ case: "putRoutine", value: { vin, uuid, offset: off, total: image.length, chunk: image.slice(off, off + chunk) } });
    }
  }
  async getRoutine(vin: string, uuid: Uint8Array): Promise<Uint8Array> {
    const parts: Uint8Array[] = [];
    let off = 0,
      total = 1;
    while (off < total) {
      const c = await this.body({ case: "getRoutine", value: { vin, uuid, offset: off } }, "routineChunk");
      total = c.total;
      parts.push(c.chunk);
      off += c.chunk.length;
      if (!c.chunk.length) break;
    }
    const out = new Uint8Array(off);
    let o = 0;
    for (const p of parts) {
      out.set(p, o);
      o += p.length;
    }
    return out;
  }
  deleteRoutine(vin: string, uuid: Uint8Array) {
    return this.request({ case: "deleteRoutine", value: { vin, uuid } });
  }
  runRoutine(vin: string, uuid: Uint8Array, skipVinCheck = false) {
    return this.request({ case: "runRoutine", value: { vin, uuid, skipVinCheck } });
  }
  routineInput(choice: number) {
    return this.request({ case: "routineInput", value: { choice } });
  }
  abortRoutine() {
    return this.request({ case: "abortRoutine", value: {} });
  }
  learnFetch(max = 200) {
    return this.body({ case: "learnFetch", value: { max } }, "learnFrames");
  }

  /* ------------------------------------------------------------ OTA */
  /** Stream an image with up to `window` chunks in flight; the device applies them in order. */
  async otaPush(image: Uint8Array, sha256: Uint8Array, signature: Uint8Array, version: string, onProgress?: (pct: number) => void, chunk = 1800, window = 4) {
    await this.request({ case: "otaBegin", value: { size: image.length, sha256, signature, version } }, 30000);
    const inflight: Promise<unknown>[] = [];
    let done = 0;
    for (let off = 0; off < image.length; off += chunk) {
      inflight.push(this.request({ case: "otaChunk", value: { offset: off, data: image.slice(off, off + chunk) } }, 60000));
      if (inflight.length >= window) {
        await inflight.shift();
        onProgress?.(Math.min(100, Math.round((++done * chunk * 100) / image.length)));
      }
    }
    await Promise.all(inflight);
    onProgress?.(100);
    return this.body({ case: "otaEnd", value: {} }, "ota", 60000);
  }
  otaPull(url: string, size: number, sha256: Uint8Array, signature: Uint8Array, version: string) {
    return this.request({ case: "otaPull", value: { url, size, sha256, signature, version } });
  }

  /* ------------------------------------------------------------ simulator */
  sim(opts: { scenario?: string; fault?: string; toolScript?: string } = {}) {
    return this.body({ case: "simControl", value: { scenario: opts.scenario ?? "", fault: opts.fault ?? "", toolScript: opts.toolScript ?? "" } }, "sim");
  }
}

export { Mode, Bus, Profile, Status };
