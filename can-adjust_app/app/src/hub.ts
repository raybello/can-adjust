// The app's live hub: one connection to one device over any transport, the
// live model it feeds, and the snapshot the shell reads at 10 Hz.
//
// Exact hands transport bytes over in stream mappers and native-module reads;
// they go into a QueuedTransport and are delivered to the DeviceClient by
// pump(), which runs inside liveState's answer. Requests awaited by other
// answers (mutations) resolve during that pump.
import {
  Bus, decodeBatch, DeviceClient, type DeviceStatus, LiveModel, Mode, type Pairing, pairBegin, parseMode01, PID_BY_ID, Profile, pump,
  QueuedTransport, randomBytes, SignalSet, sigKey, type TransportKind,
} from '../core/index.ts';
import type { Store } from '../app.contract.d.ts';
import { recorder } from './recorder.ts';

export type LinkState = 'idle' | 'connecting' | 'open' | 'auth' | 'unpaired' | 'ready' | 'closed';

export interface Conn {
  attempt: number;
  kind: TransportKind;
  target: string; // ws URL, BLE peripheral id, serial port id
  name: string;
  t: QueuedTransport;
  c: DeviceClient;
  link: LinkState;
  error: string;
  deviceId: string;
  fw: string;
  variant: string;
  sim: boolean;
  paired: boolean;
  pairingOpen: boolean;
  profile: Profile;
  authStarted: boolean;
  /** Sends queued writes. Native hosts allow socket.send only inside an answer in flight, so writes wait for the pump. */
  flush?: () => void;
}

export const hub = {
  conn: undefined as Conn | undefined,
  attempt: 0,
  model: new LiveModel({ frameCapacity: 200_000 }),
  signals: new SignalSet(),
  status: undefined as DeviceStatus | undefined,
  mode: Mode.IDLE,
  streaming: false,
  wantStream: true,
  routine: { active: false, state: '', step: 0, progress: 0, text: '', choices: [] as string[], result: '', ok: false },
  ota: { active: false, state: '', progress: 0, msg: '' },
  logSeq: 0,
  store: undefined as Store | undefined,
  /** Work that must send from the pump (Exact admits at most 256 socket operations per answer). */
  tasks: new Set<() => void>(),
};

/* ------------------------------------------------------------------ app log */
const LEVELS = ['E', 'W', 'I', 'D', 'V'];
export function log(level: 'E' | 'W' | 'I' | 'D', tag: string, msg: string): void {
  hub.model.addLog({ t: Date.now(), level: LEVELS.indexOf(level), tag, msg });
  hub.logSeq++;
}

/* ------------------------------------------------------------------ pairings (secret.keep) */
type SavedPairing = { clientId: string; ltk: string; name: string; transport: string; target: string; at: number };
const b64 = (d: Uint8Array) => btoa(String.fromCharCode(...d));
const unb64 = (s: string) => Uint8Array.from(atob(s), (c) => c.charCodeAt(0));
export { b64, unb64 };

export function pairings(store: Store): Record<string, SavedPairing> {
  try {
    return JSON.parse(store.get('pairings') ?? '{}') as Record<string, SavedPairing>;
  } catch {
    return {};
  }
}
function savePairing(store: Store, deviceId: string, p: SavedPairing): void {
  const all = pairings(store);
  all[deviceId] = p;
  store.set('pairings', JSON.stringify(all));
}
export function forgetPairing(store: Store, deviceId: string): void {
  const all = pairings(store);
  delete all[deviceId];
  store.set('pairings', JSON.stringify(all));
}

/* ------------------------------------------------------------------ connection */
export function connect(kind: TransportKind, target: string, name = ''): Conn {
  hub.conn?.t.close();
  const t = new QueuedTransport(kind);
  const c = new DeviceClient(t);
  const conn: Conn = {
    attempt: ++hub.attempt, kind, target, name, t, c, link: 'connecting', error: '', deviceId: '', fw: '', variant: '', sim: false,
    paired: false, pairingOpen: false, profile: Profile.UNSET, authStarted: false,
  };
  hub.conn = conn;
  hub.status = undefined;
  hub.streaming = false;
  wire(conn);
  log('I', 'link', `connecting over ${kind} to ${name || target}`);
  return conn;
}

export function disconnect(): void {
  const c = hub.conn;
  if (!c) return;
  c.t.close();
  c.link = 'idle';
  hub.conn = undefined;
  hub.streaming = false;
  log('I', 'link', 'disconnected');
}

function wire(conn: Conn): void {
  const { c } = conn;
  c.on('close', (reason) => {
    if (conn.link !== 'idle') conn.link = 'closed';
    conn.error = reason ?? '';
    hub.streaming = false;
    log('W', 'link', `link closed: ${reason ?? ''}`);
  });
  c.on('frames', (b) => {
    const now = Date.now();
    const frames = decodeBatch(b);
    if (b.learn) {
      learnSink?.(frames);
      return;
    }
    hub.model.addFrames(frames, now, b.dropped);
    hub.signals.decode(frames, (d, v) => hub.model.addSignal(sigKey(d), d.name, d.unit, now, v));
    recorder.add(frames, b.dropped);
  });
  c.on('idStats', (s) => {
    if (!hub.streaming) hub.model.applyIdStats(s.stats, Date.now());
  });
  c.on('log', (l) => {
    hub.model.addLog({ t: Date.now(), level: Math.min(4, l.level), tag: l.tag, msg: l.msg });
    hub.logSeq++;
  });
  c.on('status', (s) => {
    hub.status = s;
    hub.mode = s.mode;
  });
  c.on('mode', (m) => {
    hub.mode = m.mode;
    log('I', 'mode', `mode ${Mode[m.mode]}`);
  });
  c.on('bus', (e) => log(e.kind === 'bus_off' || e.kind === 'rate_mismatch' ? 'W' : 'I', 'bus', `${e.bus === Bus.TOOL ? 'CAN2' : 'CAN1'}: ${e.kind.replaceAll('_', ' ')}`));
  c.on('signals', (s) => {
    const now = Date.now();
    for (const r of s.responses) {
      for (const [pid, d] of parseMode01(r.data)) {
        const def = PID_BY_ID.get(pid);
        if (def) hub.model.addSignal(`pid:${pid.toString(16)}`, def.name, def.unit, now, def.decode(d));
      }
    }
  });
  c.on('routine', (e) => {
    const names = ['', 'running', 'prompt', 'done', 'failed', 'aborted'];
    hub.routine = {
      active: e.state === 1 || e.state === 2, state: names[e.state] ?? String(e.state), step: e.step, progress: e.progress, text: e.text,
      choices: e.choices, result: e.state >= 3 ? e.text : hub.routine.result, ok: e.state === 3 && e.result === 0,
    };
    if (e.state >= 3) log(e.state === 3 ? 'I' : 'W', 'routine', `${names[e.state]}: ${e.text}`);
  });
  c.on('ota', (o) => {
    const names = ['idle', 'receiving', 'verifying', 'ready, rebooting', 'failed'];
    hub.ota = { active: o.state === 1 || o.state === 2, state: names[o.state] ?? '', progress: o.progress, msg: o.msg };
  });
  c.on('autoBaud', (a) => log('I', 'bus', `auto-baud ${a.bus ? 'CAN2' : 'CAN1'}: ${a.found ? `${a.nominalBps / 1000}k${a.fd ? ` / ${a.dataBps / 1e6}M FD` : ''}` : 'no traffic'}`));
}

export let learnSink: ((f: ReturnType<typeof decodeBatch>) => void) | undefined;
export function setLearnSink(fn: typeof learnSink): void {
  learnSink = fn;
}

/** Hello, then authenticate with a saved key. Randomness is drawn before the first await. */
async function authenticate(conn: Conn, store: Store): Promise<void> {
  const cn = randomBytes(16);
  conn.link = 'auth';
  try {
    const h = await conn.c.hello('can-adjust app');
    Object.assign(conn, { deviceId: h.deviceId, fw: h.fwVersion, variant: h.variant, sim: h.sim, paired: h.paired, pairingOpen: h.pairingOpen, profile: h.profile });
    const saved = pairings(store)[h.deviceId];
    if (!saved) {
      conn.link = 'unpaired';
      log('I', 'pair', `${h.deviceId} is not paired with this app${h.pairingOpen ? '; its pairing window is open' : ''}`);
      return;
    }
    await conn.c.authenticate({ clientId: unb64(saved.clientId), ltk: unb64(saved.ltk), deviceId: h.deviceId }, cn);
    await afterAuth(conn);
  } catch (e) {
    conn.error = String((e as Error).message ?? e);
    conn.link = conn.link === 'auth' ? 'closed' : conn.link;
    log('E', 'auth', conn.error);
  }
}

async function afterAuth(conn: Conn): Promise<void> {
  conn.link = 'ready';
  log('I', 'auth', `authenticated with ${conn.deviceId} (fw ${conn.fw}, ${conn.variant})`);
  await conn.c.setTime().catch(() => undefined);
  hub.status = await conn.c.status().catch(() => undefined);
  if (hub.status) hub.mode = hub.status.mode;
  await setStream(hub.wantStream);
}

/** Pair now (the device's pairing window must be open). */
export async function pairNow(store: Store, profile: Profile): Promise<string> {
  const conn = hub.conn;
  if (!conn) throw new Error('not connected');
  const st = pairBegin();
  const cn = randomBytes(16);
  const p: Pairing = await conn.c.pair('can-adjust app', st);
  savePairing(store, p.deviceId, { clientId: b64(p.clientId), ltk: b64(p.ltk), name: conn.name || p.deviceId, transport: conn.kind, target: conn.target, at: Date.now() });
  log('I', 'pair', `paired with ${p.deviceId}`);
  await conn.c.authenticate(p, cn);
  if (profile !== Profile.UNSET) await conn.c.setProfile(profile);
  conn.profile = profile !== Profile.UNSET ? profile : conn.profile;
  await afterAuth(conn);
  return p.deviceId;
}

export async function setStream(on: boolean): Promise<void> {
  const conn = hub.conn;
  hub.wantStream = on;
  if (!conn || conn.link !== 'ready') return;
  await conn.c.subscribe({ frames: on, idStats: true, statsHz: 5, deviceLog: true });
  hub.streaming = on;
}

/** Requests need an authenticated link. */
export function client(): DeviceClient {
  const conn = hub.conn;
  if (!conn || conn.link !== 'ready') throw new Error('No device connected. Connect one first.');
  return conn.c;
}

/** Deliver received records, expire overdue requests, start authentication when a link opens. */
export function pumpHub(store: Store): void {
  const conn = hub.conn;
  hub.store = store;
  if (!conn) return;
  pump(conn.t, conn.c, Date.now());
  for (const task of hub.tasks) task();
  if (conn.link === 'open' && !conn.authStarted) {
    conn.authStarted = true;
    void authenticate(conn, store);
  }
  conn.flush?.();
}

/* ------------------------------------------------------------------ the shell's snapshot */
const STATES = ['error-active', 'warning', 'error-passive', 'bus-off'];
const MODES: Record<number, string> = { [Mode.IDLE]: 'idle', [Mode.PASS_THROUGH]: 'pass', [Mode.LEARN]: 'learn', [Mode.SCANNER]: 'scanner', [Mode.ROUTINE]: 'routine' };
const PROFILES: Record<number, string> = { [Profile.UNSET]: '', [Profile.CONNECTED]: 'Connected', [Profile.BT_ONLY]: 'Bluetooth-only' };
export const bitrateText = (bps: number) => (bps >= 1e6 ? `${bps / 1e6}M` : `${bps / 1000}k`);

export function snapshot(seq: number) {
  const conn = hub.conn;
  const s = hub.status;
  const now = Date.now();
  const buses = (s?.buses ?? []).map((b) => ({
    bus: b.bus,
    name: b.bus === Bus.TOOL ? 'CAN2 · tool' : 'CAN1 · vehicle',
    bitrate: b.config ? `${bitrateText(b.config.nominalBps)}${b.config.fd ? ` / ${bitrateText(b.config.dataBps)}` : ''}` : '—',
    fd: !!b.config?.fd,
    load: b.loadX10 / 10,
    state: STATES[b.state] ?? String(b.state),
    rxFps: b.rxFps,
    txFps: b.txFps,
    errors: b.errors,
    blocked: b.blockedTotal,
    up: b.up,
    active: b.active,
  }));
  return {
    seq,
    attempt: conn?.attempt ?? 0,
    link: conn?.link ?? 'idle',
    transport: conn?.kind ?? '',
    target: conn?.target ?? '',
    error: conn?.error ?? '',
    deviceId: conn?.deviceId ?? '',
    fw: conn?.fw ?? '',
    variant: conn?.variant ?? '',
    sim: conn?.sim ?? false,
    paired: conn?.paired ?? false,
    pairingOpen: s?.pairingOpen ?? conn?.pairingOpen ?? false,
    profile: PROFILES[s?.profile ?? conn?.profile ?? 0] ?? '',
    mode: conn?.link === 'ready' ? (MODES[hub.mode] ?? '') : '',
    fps: hub.model.fps(now),
    frames: hub.model.framesTotal,
    dropped: hub.model.droppedTotal + (s?.framesDropped ?? 0),
    ids: hub.model.ids.size,
    latencyUs: s?.latP99Us ?? 0,
    uptime: s?.uptimeS ?? 0,
    heapKb: Math.round((s?.heapFree ?? 0) / 1024),
    toolActive: s?.toolActive ?? false,
    vin: s?.vin ?? '',
    wifi: s?.wifiConnected ? `${s.ssid} (${s.ip})` : '',
    buses,
    routine: hub.routine,
    ota: hub.ota,
    streaming: hub.streaming,
    logs: hub.logSeq,
    logging: recorder.active,
    logFrames: recorder.count,
  };
}
