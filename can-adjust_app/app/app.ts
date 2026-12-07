// M2.0 spike: WebSocket to the device (or simulator) through @canadjust/core,
// a host-driven pump, live statistics and a Canvas heat map.
import { decodeBatch, DeviceClient, Mode, type Pairing, pump, QueuedTransport } from './core/index.ts';
import { gcm } from '@noble/ciphers/aes.js';
import type { Answer, Draw, Result, Sources, Store } from './app.contract.d.ts';

export const grants = ['net.websocket loopback', 'net.websocket local-network', 'net.websocket ws:', 'secret.keep pairings', 'device.bluetooth blePurpose', 'device.local-network lanPurpose', 'net.dns-sd _canadjust._tcp'].join('\n');

type Conn = { attempt: number; url: string; t: QueuedTransport; c: DeviceClient; status: string; error: string; authed: boolean; deviceId: string; fw: string };
let conn: Conn | undefined;

// live model
const stats = { frames: 0, batches: 0, dropped: 0, bytes: 0, fps: 0, lastFrames: 0, lastAt: 0, pumpMs: 0 };
type Cell = { id: number; bus: number; count: number; rate: number; last: number; changed: number; data: Uint8Array; flash: number };
const cells = new Map<string, Cell>();
let synthetic = 0;
// a loopback pair of sessions for the throughput test (device -> app direction)
const benchKey = new Uint8Array(16).fill(7);
let benchCtr = 0;


const b64 = (s: string) => Uint8Array.from(atob(s), (c) => c.charCodeAt(0));
const unb = (d: Uint8Array) => btoa(String.fromCharCode(...d));

function loadPairings(store: Store): Record<string, { clientId: string; ltk: string }> {
  try {
    return JSON.parse(store.get('pairings') ?? '{}');
  } catch {
    return {};
  }
}

function onFrames(now: number) {
  return (b: { baseTsUs: bigint; records: Uint8Array; dropped: number; count: number }) => {
    stats.batches++;
    stats.dropped += b.dropped;
    stats.bytes += b.records.length;
    for (const f of decodeBatch(b)) {
      stats.frames++;
      const k = `${f.bus}:${f.id}`;
      let cell = cells.get(k);
      if (!cell) cells.set(k, (cell = { id: f.id, bus: f.bus, count: 0, rate: 0, last: 0, changed: 0, data: f.data, flash: 0 }));
      let ch = 0;
      for (let i = 0; i < f.data.length; i++) if (f.data[i] !== cell.data[i]) ch |= 1 << i;
      cell.count++;
      cell.changed = ch;
      if (ch) cell.flash = now;
      cell.last = now;
      cell.data = f.data;
    }
  };
}

const sources: Sources = {
  link: ([url, attempt]) => {
    const t = new QueuedTransport('ws');
    const c = new DeviceClient(t);
    const me: Conn = { attempt, url, t, c, status: 'connecting', error: '', authed: false, deviceId: '', fw: '' };
    conn = me;
    c.on('frames', onFrames(Date.now()));
    return fetch(url, {
      exactStream(event, socket) {
        if (event.type === 'open' && socket) {
          me.status = 'open';
          t.attach((bytes: Uint8Array) => socket.send(bytes));
        } else if (event.type === 'message' && event.data instanceof ArrayBuffer) {
          t.push(new Uint8Array(event.data));
        } else if (event.type === 'close' || event.type === 'error') {
          me.status = 'closed';
          me.error = event.type === 'error' ? String(event.message ?? '') : `closed (${event.code ?? ''})`;
          t.closed(me.error);
        }
        return { status: me.status, error: me.error };
      },
    });
  },

  bleScan: ([on], _s, _st, native) => {
    if (!native?.available) return { adapter: 'unavailable', devices: [] };
    native.watch('ble.scan');
    const st = native.call({ op: 'scan', on }) as { adapter: string };
    const d = native.call({ op: 'devices' }) as { devices: { id: string; name: string; rssi: number }[] };
    return { adapter: st.adapter, devices: d.devices };
  },

  bleLink: ([id, attempt], _s, _st, native) => {
    if (!native?.available) return { status: 'unavailable', error: '' };
    native.watch('ble.link');
    let me = conn;
    if (!me || me.attempt !== attempt || me.url !== `ble:${id}`) {
      const t = new QueuedTransport('ble');
      const c = new DeviceClient(t);
      me = { attempt, url: `ble:${id}`, t, c, status: 'connecting', error: '', authed: false, deviceId: '', fw: '' };
      conn = me;
      c.on('frames', onFrames(Date.now()));
      native.call({ op: 'connect', id });
    }
    const r = native.call({ op: 'read' }) as { link: string; error: string; mtu: number; data: string };
    if (r.data) me.t.pushBle(b64(r.data));
    if (r.link === 'ready' && !me.t.attached) {
      me.t.mtu = r.mtu;
      const n = native;
      me.t.attach((bytes: Uint8Array) => n.call({ op: 'write', data: [unb(bytes)] }));
      me.status = 'open';
    }
    if (r.link === 'failed') { me.status = 'closed'; me.error = r.error; me.t.closed(r.error); }
    return { status: me.status, error: r.error };
  },

  authenticate: async ([attempt], store) => {
    const me = conn;
    if (!me || me.attempt !== attempt) return { ok: false, error: 'not connected', deviceId: '', fw: '' };
    try {
      const h = await me.c.hello('can-adjust app');
      const all = loadPairings(store);
      let p: Pairing | undefined;
      const saved = all[h.deviceId];
      if (saved) p = { clientId: b64(saved.clientId), ltk: b64(saved.ltk), deviceId: h.deviceId };
      else if (h.pairingOpen) {
        p = await me.c.pair('can-adjust app');
        all[h.deviceId] = { clientId: unb(p.clientId), ltk: unb(p.ltk) };
        store.set('pairings', JSON.stringify(all));
      } else return { ok: false, error: 'not paired and the pairing window is closed', deviceId: h.deviceId, fw: h.fwVersion };
      await me.c.authenticate(p);
      me.authed = true;
      me.deviceId = h.deviceId;
      me.fw = h.fwVersion;
      await me.c.subscribe({ frames: true, idStats: false });
      return { ok: true, error: '', deviceId: h.deviceId, fw: h.fwVersion };
    } catch (e) {
      return { ok: false, error: String((e as Error).message ?? e), deviceId: '', fw: '' };
    }
  },

  sim: async ([scenario]) => {
    const me = conn;
    if (!me?.authed) return { ok: false, error: 'not authenticated', deviceId: '', fw: '' };
    try {
      await me.c.sim({ scenario });
      await me.c.setMode(Mode.PASS_THROUGH).catch(() => undefined);
      return { ok: true, error: '', deviceId: me.deviceId, fw: me.fw };
    } catch (e) {
      return { ok: false, error: String((e as Error).message ?? e), deviceId: '', fw: '' };
    }
  },

  pump: ([n]): Result<'pump'> => {
    const t0 = Date.now();
    if (conn) pump(conn.t, conn.c, t0);
    // synthetic IDs to load the heat map to 300 cells
    for (let i = 0; i < n; i++) {
      const k = `9:${0x100 + i}`;
      if (!cells.has(k)) cells.set(k, { id: 0x100 + i, bus: 9, count: 0, rate: 0, last: t0, changed: 0, data: new Uint8Array(8), flash: 0 });
      const cell = cells.get(k)!;
      if ((i * 7 + synthetic) % 5 === 0) {
        cell.count++;
        cell.last = t0;
        cell.flash = t0;
        cell.changed = 1 << (synthetic % 8);
      }
    }
    synthetic++;
    // load test: n/300*bench frames per 50 ms tick, as sealed records, through GCM open + decode + model
    if (n >= 300) {
      const per = 120; // 120 frames / 50 ms = 2400 frames/s
      const recs = new Uint8Array(per * 18);
      for (let i = 0; i < per; i++) { const o = i * 18; recs[o + 2] = (0x500 + (i % 40)) & 0xff; recs[o + 3] = 5; recs[o + 6] = 8; recs[o + 10] = synthetic & 0xff; recs[o + 11] = i; }
      const nonce = new Uint8Array(12);
      new DataView(nonce.buffer).setUint32(4, ++benchCtr, true);
      const sealed = gcm(benchKey, nonce).encrypt(recs);
      const plain = gcm(benchKey, nonce).decrypt(sealed);
      onFrames(t0)({ baseTsUs: 0n, records: plain, dropped: 0, count: per });
    }
    if (t0 - stats.lastAt >= 1000) {
      stats.fps = Math.round(((stats.frames - stats.lastFrames) * 1000) / Math.max(1, t0 - stats.lastAt));
      stats.lastFrames = stats.frames;
      stats.lastAt = t0;
    }
    stats.pumpMs = Date.now() - t0;
    return {
      frames: stats.frames,
      fps: stats.fps,
      dropped: stats.dropped,
      ids: cells.size,
      queued: conn?.t.queued ?? 0,
      inflight: conn?.c.inFlight ?? 0,
      pumpMs: stats.pumpMs,
      draws: drawn,
      drawMs: Math.round(drawMs * 10) / 10,
    };
  },
};

export const answer: Answer = (source, args, store, storage, native) => sources[source](args, store, storage, native);

// Canvas heat map, drawn straight from the live model every display frame.
export const surfaces = { heat: 1 };
let drawn = 0;
let drawMs = 0;
export const draw: Draw = (surface, _args, ctx, frame) => {
  if (surface !== 'heat') return false;
  const now = Date.now();
  const t0 = performance.now();
  const w = frame.width, h = frame.height;
  ctx.fillStyle = '#0b0d10';
  ctx.fillRect(0, 0, w, h);
  const list = [...cells.values()].sort((a, b) => a.bus - b.bus || a.id - b.id);
  const cols = Math.max(1, Math.floor(w / 44));
  const cw = w / cols, chh = 22;
  ctx.font = '10px monospace';
  for (let i = 0; i < list.length; i++) {
    const c = list[i]!;
    const x = (i % cols) * cw, y = Math.floor(i / cols) * chh;
    const age = Math.min(1, (now - c.last) / 3000);
    const flash = Math.max(0, 1 - (now - c.flash) / 300);
    const hue = 200 - Math.min(160, c.count % 160);
    ctx.fillStyle = `hsl(${hue} 70% ${12 + (1 - age) * 38 + flash * 20}%)`;
    ctx.fillRect(x + 1, y + 1, cw - 2, chh - 2);
    ctx.fillStyle = '#e6edf3';
    ctx.fillText(c.id.toString(16).toUpperCase(), x + 4, y + 15);
  }
  drawn++;
  drawMs = drawMs * 0.9 + (performance.now() - t0) * 0.1;
  ctx.fillStyle = '#7d8590';
  ctx.fillText(`draws ${drawn}`, 4, h - 6);
  return true;
};
