// Links (WebSocket stream, BLE native module, USB serial), discovery and pairing.
import { attachedPorts, getPorts, serialInput, write as serialWrite } from '@exact/serial';
import { resolveService } from '@exact/local-network';
import { Profile } from '../core/index.ts';
import type { NativeModule as Native, Sources } from '../app.contract.d.ts';
import { b64, client, connect, disconnect, forgetPairing, hub, log, pairNow, pairings, unb64 } from './hub.ts';

/** Hardware-in-the-loop: use the real radio even under the test driver (build with CANADJUST_REAL_BLE=1). */
const REAL_BLE_ENV = import.meta.env.CANADJUST_REAL_BLE ?? '0';
const REAL_BLE = REAL_BLE_ENV === '1';

const ok = (text = '') => ({ ok: true, error: '', text });
const fail = (e: unknown) => ({ ok: false, error: String((e as Error)?.message ?? e), text: '' });

type BleRead = { adapter: string; link: string; error: string; mtu: number; data: string; info: string };

export const connectSources: Pick<
  Sources,
  'wsLink' | 'bleLink' | 'serialLink' | 'bleScan' | 'serialPorts' | 'knownDevices' | 'connectTo' | 'connectLanService' | 'disconnectNow' | 'pairDevice' | 'forgetDevice' | 'wifiNetworks' | 'scanWifiNets' | 'addWifiNet' | 'forgetWifiNet'
> = {
  /* ---------------------------------------------------------------- WebSocket */
  wsLink: ([url, attempt]) => {
    const conn = hub.conn;
    if (!conn || conn.attempt !== attempt || conn.kind !== 'ws') return { status: 'stale', error: '' };
    return fetch(url, {
      exactStream(event, socket) {
        if (hub.conn !== conn) return { status: 'stale', error: '' };
        if (event.type === 'open' && socket) {
          conn.link = 'open';
          // Native hosts refuse socket.send after an answer's first await ("only in a mutation's
          // synchronous source, its socket's own mapper or an answer in flight"), so a request
          // sent after `await` would throw. Send at once where the host allows it; otherwise
          // queue, and the pump (liveState answer) and this mapper flush the queue in order.
          const out: Uint8Array[] = [];
          conn.t.attach((bytes: Uint8Array) => {
            if (out.length === 0) {
              try {
                socket.send(bytes);
                return;
              } catch {
                // not allowed here: queued below
              }
            }
            out.push(bytes);
          });
          conn.flush = () => {
            try {
              while (out.length) socket.send(out[0]), out.shift();
            } catch (e) {
              log('E', 'ws', `send failed: ${String((e as Error)?.message ?? e)}`);
            }
          };
        } else if (event.type === 'message' && event.data instanceof ArrayBuffer) {
          conn.t.push(new Uint8Array(event.data));
          conn.flush?.();
        } else if (event.type === 'close' || event.type === 'error') {
          const why = event.type === 'error' ? `${event.message ?? 'connection failed'}` : `closed (${event.code ?? ''})`;
          conn.t.closed(why);
          conn.link = 'closed';
          conn.error = why.includes('No route') || why.includes('EHOSTUNREACH') ? `${why}. If the device is on your network, this app may lack Local Network permission.` : why;
        }
        return { status: conn.link, error: conn.error };
      },
    });
  },

  /* ---------------------------------------------------------------- Bluetooth (native module) */
  bleLink: ([id, attempt], _store, _storage, native) => {
    const conn = hub.conn;
    if (!conn || conn.attempt !== attempt || conn.kind !== 'ble') return { status: 'stale', error: '' };
    if (!native?.available) {
      conn.link = 'closed';
      conn.error = 'Bluetooth is not available in this build of the app.';
      return { status: 'closed', error: conn.error };
    }
    native.watch('ble.link');
    if (!conn.t.attached && conn.link === 'connecting' && !(conn as { bleStarted?: boolean }).bleStarted) {
      (conn as { bleStarted?: boolean }).bleStarted = true;
      native.call({ real: REAL_BLE, op: 'connect', id });
    }
    const r = native.call({ real: REAL_BLE, op: 'read' }) as unknown as BleRead;
    if (r.data) conn.t.pushBle(unb64(r.data));
    if (r.link === 'ready' && !conn.t.attached) {
      conn.t.mtu = r.mtu;
      const n: Native = native;
      let batch: string[] = [];
      conn.t.attach((bytes: Uint8Array) => {
        batch.push(b64(bytes));
        // one native call per record: the chunks of a record arrive together
        if (batch.length >= 1) {
          n.call({ real: REAL_BLE, op: 'write', data: batch });
          batch = [];
        }
      });
      conn.link = 'open';
      log('I', 'ble', `link ready, ATT MTU ${r.mtu}${r.info ? ` (${r.info})` : ''}`);
    }
    if (r.link === 'failed' && conn.link !== 'closed') {
      conn.t.closed(r.error);
      conn.link = 'closed';
      conn.error = r.error;
    }
    return { status: conn.link, error: conn.error };
  },

  bleScan: ([on], _store, _storage, native) => {
    if (!native?.available) return { adapter: 'unavailable', devices: [] };
    native.watch('ble.scan');
    const st = native.call({ real: REAL_BLE, op: 'scan', on }) as { adapter: string };
    const d = native.call({ real: REAL_BLE, op: 'devices' }) as { devices: { id: string; name: string; rssi: number }[] };
    return { adapter: st.adapter, devices: d.devices };
  },

  /* ---------------------------------------------------------------- USB serial */
  serialLink: async ([connection, attempt]) => {
    const conn = hub.conn;
    if (!conn || conn.attempt !== attempt || conn.kind !== 'serial') return { status: 'stale', error: '' };
    if (!conn.t.attached) {
      conn.t.attach((bytes: Uint8Array) => void serialWrite({ connection, data: b64(bytes) }).catch((e: unknown) => log('E', 'usb', String(e))));
      conn.link = 'open';
    }
    try {
      const input = await serialInput({ connection, interval: 50 });
      if (input.data) conn.t.pushSerial(unb64(input.data));
      for (const line of conn.t.text.splice(0)) log('D', 'console', line);
      if (input.done) {
        conn.t.closed('port closed');
        conn.link = 'closed';
      }
    } catch (e) {
      conn.t.closed(String((e as Error).message ?? e));
      conn.link = 'closed';
      conn.error = String((e as Error).message ?? e);
    }
    return { status: conn.link, error: conn.error };
  },

  serialPorts: ([attached, available]) => (!available ? [] : attached ? attachedPorts({}) : getPorts({})),

  /* ---------------------------------------------------------------- discovery and pairing */
  knownDevices: (_args, store) =>
    Object.entries(pairings(store))
      .map(([deviceId, p]) => ({
        deviceId,
        name: p.name ?? deviceId,
        transport: p.transport ?? 'ws',
        target: p.target ?? '',
        when: p.at ? `paired ${new Date(p.at).toISOString().slice(0, 10)}` : '',
      }))
      .sort((a, b) => a.deviceId.localeCompare(b.deviceId)),

  connectTo: ([kind, target, name]) => {
    if (!target) return fail('Enter an address or choose a device.');
    if (kind === 'ws' && !/^wss?:\/\//.test(target)) return fail('The address starts with ws:// (for example ws://ca-e911bc.local:8730/v1).');
    connect(kind as 'ws' | 'ble' | 'serial', target, name);
    return ok(`Connecting to ${name || target}…`);
  },

  connectLanService: async ([name]) => {
    try {
      const s = await resolveService({ name, type: '_canadjust._tcp' });
      const host = s.addresses.find((a: string) => /^\d+\.\d+\.\d+\.\d+$/.test(a)) ?? s.host;
      const url = `ws://${host}:${s.port}/v1`;
      connect('ws', url, name);
      return ok(`Connecting to ${name} at ${url}…`);
    } catch (e) {
      return fail(e);
    }
  },

  disconnectNow: () => {
    disconnect();
    return ok('Disconnected.');
  },

  pairDevice: async ([profile], store) => {
    try {
      const id = await pairNow(store, profile === 'bt-only' ? Profile.BT_ONLY : Profile.CONNECTED);
      return ok(`Paired with ${id}.`);
    } catch (e) {
      const m = String((e as Error).message ?? e);
      return fail(/NOT_PAIRING|pairing/i.test(m) ? 'The pairing window is closed. Hold BOOT on the device for 3 seconds, then press Pair again.' : m);
    }
  },

  forgetDevice: ([deviceId], store) => {
    forgetPairing(store, deviceId);
    return ok(`Forgot ${deviceId}. To remove this app from the device too, revoke it in Device → Paired clients.`);
  },

  /* ---------------------------------------------------------------- Wi-Fi on the device */
  wifiNetworks: async () => {
    const r = await client().listWifi();
    return r.nets.map((n) => ({ ssid: n.ssid, rssi: n.rssi, secure: n.secure, priority: n.priority }));
  },
  scanWifiNets: async () => {
    const r = await client().scanWifi();
    const seen = new Map<string, { ssid: string; rssi: number; secure: boolean; priority: number }>();
    for (const n of r.nets) if (n.ssid && (!seen.has(n.ssid) || seen.get(n.ssid)!.rssi < n.rssi)) seen.set(n.ssid, { ssid: n.ssid, rssi: n.rssi, secure: n.secure, priority: 0 });
    return [...seen.values()].sort((a, b) => b.rssi - a.rssi);
  },
  addWifiNet: async ([ssid, psk, priority]) => {
    try {
      await client().addWifi(ssid, psk, priority);
      return ok(`Added ${ssid}. The device joins it when it is in range.`);
    } catch (e) {
      return fail(e);
    }
  },
  forgetWifiNet: async ([ssid]) => {
    try {
      await client().forgetWifi(ssid);
      return ok(`Forgot ${ssid}.`);
    } catch (e) {
      return fail(e);
    }
  },
};

export { ok, fail };
