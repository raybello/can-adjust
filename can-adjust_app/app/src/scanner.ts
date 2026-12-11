// Scanner: VIN (+ NHTSA vPIC), readiness, modules and their DTCs with
// descriptions (bundled library + the person's own definitions), freeze
// frame, clearing, live PIDs.
import { analyzeModuleScan, decodePid, decodeReadiness, decodeVin, DtcDatabase, dtcStatus, dtcText, isValidDtcCode, normalizeDtcCode, parseVpic, PID_BY_ID, PIDS, supportedPids, vpicUrl } from '../core/index.ts';
import type { Sources, Storage } from '../app.contract.d.ts';
import dtcLibrary from '../shared/dtc.json';
import { client, hub, log } from './hub.ts';
import { fail, ok } from './connect.ts';
import { readJson, writeJson } from './files.ts';

export const scannerGrants = ['net.fetch https://vpic.nhtsa.dot.gov'];

/** Distributable builds set CANADJUST_DISTRIBUTABLE=1 to exclude the dev-only DTC gist. */
const DISTRIBUTABLE_ENV = import.meta.env.CANADJUST_DISTRIBUTABLE ?? '0';
const DISTRIBUTABLE = DISTRIBUTABLE_ENV === '1';

const USER_DTC = 'app:/data/dtc-user.json';
const db = new DtcDatabase(DISTRIBUTABLE ? {} : (dtcLibrary as Record<string, string>));
let userLoaded = false;
let userDefs: Record<string, string> = {};
async function loadUser(storage: Storage): Promise<void> {
  if (userLoaded) return;
  userLoaded = true;
  userDefs = await readJson<Record<string, string>>(storage, USER_DTC, {});
  db.importUser(userDefs, { replace: true });
}

const hex = (n: number, w = 3) => n.toString(16).toUpperCase().padStart(w, '0');
const MODULE_NAMES: Record<number, string> = { 0x7e0: 'Engine (ECM)', 0x7e1: 'Transmission (TCM)', 0x7e2: 'Hybrid / EV', 0x760: 'ABS / brakes', 0x726: 'Body (BCM)', 0x737: 'Airbags (SRS)', 0x752: 'Instrument cluster', 0x7e3: 'Gateway' };
const KINDS = ['stored', 'pending', 'permanent'] as const;
let modules: { txId: number; rxId: number; ext: boolean }[] = [];
let polling: number[] = [];

function moduleName(tx: number, ext: boolean): string {
  if (ext) return `Module ${hex(tx & 0xff, 2)} (29-bit)`;
  return MODULE_NAMES[tx] ?? `Module ${hex(tx)}`;
}

export const scannerSources: Pick<
  Sources,
  'readVehicle' | 'lookupVin' | 'readReadinessMon' | 'scanEcus' | 'readCodes' | 'clearCodes' | 'defineDtc' | 'freezeFrame' | 'supportedPidList' | 'pollList' | 'setPolling'
> = {
  readVehicle: async () => {
    try {
      const { vin } = await client().readVin();
      const d = decodeVin(vin);
      log('I', 'scan', `VIN ${vin}`);
      return { ok: true, error: '', vin, valid: d.valid, maker: d.manufacturer ?? `WMI ${d.wmi}`, year: d.modelYear ? String(d.modelYear) : '' };
    } catch (e) {
      return { ok: false, error: String((e as Error).message ?? e), vin: '', valid: false, maker: '', year: '' };
    }
  },

  lookupVin: async ([vin]) => {
    if (!vin) return { make: '', model: '', year: '', trim: '', body: '', engine: '', fuel: '', plant: '', error: 'Read the VIN first.' };
    try {
      const r = await fetch(vpicUrl(vin), { exactTimeout: 15000 });
      return parseVpic(await r.json());
    } catch (e) {
      return { make: '', model: '', year: '', trim: '', body: '', engine: '', fuel: '', plant: '', error: `NHTSA vPIC is unreachable: ${(e as Error).message ?? e}` };
    }
  },

  readReadinessMon: async () => {
    try {
      const r = await client().readReadiness();
      const rsp = r.responses.find((x) => x.data[0] === 0x41 && x.data[1] === 0x01);
      if (!rsp) return { ok: false, error: 'No module answered mode 01 PID 01.', mil: false, dtcCount: 0, compression: false, monitors: [] };
      const d = decodeReadiness(rsp.data.slice(2));
      return { ok: true, error: '', mil: d.mil, dtcCount: d.dtcCount, compression: d.compression, monitors: d.monitors.map((m) => ({ name: m.name, supported: m.supported, complete: m.complete })) };
    } catch (e) {
      return { ok: false, error: String((e as Error).message ?? e), mil: false, dtcCount: 0, compression: false, monitors: [] };
    }
  },

  scanEcus: async ([include29]) => {
    const r = await client().scanModules(include29);
    const summary = analyzeModuleScan(r);
    modules = summary.modules.map((m) => ({ txId: m.txId, rxId: m.rxId, ext: m.ext }));
    log('I', 'scan', `${summary.accessibleCount} accessible, ${summary.blockedCount} gateway-blocked${summary.gatewaySuspected ? ' (SGW suspected)' : ''}`);
    return {
      gatewaySuspected: summary.gatewaySuspected,
      gatewayNote: summary.gatewayNote,
      modules: summary.modules.map((m) => ({
        key: `${m.ext ? 'x' : ''}${m.txId}`,
        tx: m.txId,
        rx: m.rxId,
        ext: m.ext,
        blocked: !!m.blocked,
        nrc: m.nrc ? `NRC 0x${m.nrc.toString(16).toUpperCase().padStart(2, '0')}` : '',
        name: moduleName(m.txId, m.ext),
        address: m.ext ? `${hex(m.txId, 8)} → ${hex(m.rxId, 8)}` : `${hex(m.txId)} → ${hex(m.rxId)}`,
      })),
    };
  },

  readCodes: async ([tx, rx, ext, kind], _store, storage) => {
    await loadUser(storage);
    try {
      const r = await client().readDtcs({ kind: kind as 0 | 1 | 2, txId: tx, rxId: rx, ext });
      return {
        ok: true,
        error: '',
        codes: r.dtcs.map((d, i) => {
          const code = d.text || dtcText(d.code, d.uds);
          const desc = db.describe(code);
          return {
            key: `${code}-${i}`, code, kind: KINDS[kind] ?? 'stored', description: desc ?? '', known: !!desc, user: !!userDefs[code.toUpperCase()] || !!userDefs[code.slice(0, 5).toUpperCase()],
            status: d.uds ? dtcStatus(d.status).join(', ') : '', ecu: d.ecu ? hex(d.ecu) : '',
          };
        }),
      };
    } catch (e) {
      return { ok: false, error: String((e as Error).message ?? e), codes: [] };
    }
  },

  clearCodes: async ([tx, rx, ext]) => {
    try {
      await client().clearDtcs({ txId: tx, rxId: rx, ext });
      log('W', 'scan', `cleared DTCs ${tx ? `on ${hex(tx)}` : '(OBD, all emission modules)'}`);
      return ok('Codes cleared. Readiness monitors reset until the next drive cycle.');
    } catch (e) {
      return fail(e);
    }
  },

  defineDtc: async ([code, text], _store, storage) => {
    await loadUser(storage);
    const c = normalizeDtcCode(code);
    if (!isValidDtcCode(c)) return fail('A code looks like P0301 or B1000-11.');
    const trimmed = text.trim();
    if (trimmed) {
      userDefs[c] = trimmed;
      db.define(c, trimmed);
    } else {
      delete userDefs[c];
      db.remove(c);
    }
    await writeJson(storage, USER_DTC, userDefs);
    return ok(trimmed ? `Saved your description for ${c}.` : `Removed your description for ${c}.`);
  },

  freezeFrame: async () => {
    const out: { k: string; v: string }[] = [];
    try {
      const c = client();
      const cause = await c.raw({ functional: true, data: Uint8Array.of(0x02, 0x02, 0x00) });
      const ff = cause.responses.find((x) => x.data[0] === 0x42 && x.data[1] === 0x02);
      if (!ff || (ff.data[3] === 0 && ff.data[4] === 0)) return [{ k: 'Freeze frame', v: 'none stored' }];
      out.push({ k: 'Caused by', v: dtcText((ff.data[3]! << 8) | ff.data[4]!) });
      for (const pid of [0x04, 0x05, 0x0c, 0x0d, 0x0b, 0x0f, 0x11, 0x06, 0x07]) {
        const r = await c.raw({ functional: true, data: Uint8Array.of(0x02, pid, 0x00) });
        const x = r.responses.find((y) => y.data[0] === 0x42 && y.data[1] === pid);
        if (!x) continue;
        const v = decodePid(pid, x.data.slice(3));
        if (v) out.push({ k: v.name, v: `${v.value.toFixed(v.value % 1 ? 1 : 0)} ${v.unit}` });
      }
      return out;
    } catch (e) {
      return [{ k: 'Error', v: String((e as Error).message ?? e) }];
    }
  },

  supportedPidList: async () => {
    const c = client();
    const all: number[] = [];
    for (const base of [0x00, 0x20, 0x40]) {
      const r = await c.raw({ functional: true, data: Uint8Array.of(0x01, base) }).catch(() => undefined);
      const x = r?.responses.find((y) => y.data[0] === 0x41 && y.data[1] === base);
      if (!x) break;
      all.push(...supportedPids(base, x.data.slice(2, 6)));
      if (!all.includes(base + 0x20)) break;
    }
    const list = all.length ? all : PIDS.map((p) => p.pid);
    return list.filter((p) => PID_BY_ID.has(p)).map((p) => ({ value: p.toString(16), label: `${hex(p, 2)} ${PID_BY_ID.get(p)!.name} (${PID_BY_ID.get(p)!.unit})` }));
  },

  pollList: ([_tick]) =>
    polling.map((p) => {
      const s = hub.model.series.get(`pid:${p.toString(16)}`);
      const def = PID_BY_ID.get(p)!;
      return { pid: p.toString(16), key: `pid:${p.toString(16)}`, name: def.name, value: s ? `${s.last.toFixed(s.last % 1 ? 1 : 0)}` : '—', unit: def.unit };
    }),

  setPolling: async ([pids, intervalMs]) => {
    try {
      const list = pids.map((p) => parseInt(p, 16)).filter((p) => PID_BY_ID.has(p)).slice(0, 12);
      await client().pollPids(list, intervalMs);
      polling = list;
      return ok(list.length ? `Polling ${list.length} PIDs every ${intervalMs} ms.` : 'Stopped polling.');
    } catch (e) {
      return fail(e);
    }
  },
};
