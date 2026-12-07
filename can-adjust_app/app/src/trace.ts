// Live → Trace, Graphs and Logging.
import { decodeDiag, exportLog, type Frame, frameRow, LOG_FORMATS, type LogFormat, type LogSession, matchTrace, type TraceFilter } from '../core/index.ts';
import type { Sources } from '../app.contract.d.ts';
import { hub, log } from './hub.ts';
import { fail, ok } from './connect.ts';
import { readJson, writeJson, writeText } from './files.ts';
import { LOG_DIR, packFrames, recorder, unpackFrames } from './recorder.ts';
import { ensureSignals, graphKeys, importDbc, setGraphs } from './signalstore.ts';
import { plotState } from './surfaces.ts';
import { signalCatalog } from './dashboard.ts';

let frozen: Frame[] | undefined;
const SHOWN = 400;
const EXPORTS = 'app:/data/exports';

function recent(flt: TraceFilter, max: number): Frame[] {
  const src = frozen ?? hub.model.frames.last(20_000);
  const out: Frame[] = [];
  for (let i = src.length - 1; i >= 0 && out.length < max; i--) if (matchTrace(src[i]!, flt)) out.push(src[i]!);
  return out.reverse();
}

type Meta = LogSession & { file: string };

export const traceSources: Pick<
  Sources,
  'traceRows' | 'tracePause' | 'graphSeries' | 'setGraphKeys' | 'plotCursor' | 'plotReadout' | 'importDbcFile' | 'logSessions' | 'startLogging' | 'stopLogging' | 'exportSession' | 'deleteSession'
> = {
  /* ---------------------------------------------------------------- trace */
  traceRows: ([bus, ids, text, decoded]) => {
    const flt: TraceFilter = { bus, ids, text, diagOnly: decoded };
    const t0 = hub.model.frames.at(0)?.tsUs ?? 0;
    if (decoded) {
      const msgs = decodeDiag(recent({ bus, ids, text: '', diagOnly: true }, 5000)).slice(-SHOWN);
      return {
        total: msgs.length,
        paused: !!frozen,
        rows: msgs.map((m, i) => ({
          key: `${m.t}-${i}`, t: ((m.t - t0) / 1e6).toFixed(3), bus: m.bus ? 'CAN2' : 'CAN1', dir: '', id: m.id.toString(16).toUpperCase(), len: m.len, data: m.data, note: m.text,
        })),
      };
    }
    const frames = recent(flt, SHOWN);
    return {
      total: hub.model.frames.total,
      paused: !!frozen,
      rows: frames.map((f, i) => {
        const r = frameRow(f, t0);
        return { key: `${f.tsUs}-${f.id}-${i}`, t: r.t, bus: r.bus, dir: r.dir, id: r.id, len: r.len, data: r.data, note: r.flags };
      }),
    };
  },

  tracePause: ([on]) => {
    frozen = on ? hub.model.frames.last(20_000) : undefined;
    return ok(on ? 'Paused' : 'Following');
  },

  /* ---------------------------------------------------------------- graphs */
  graphSeries: async (_args, _store, storage) => {
    await ensureSignals(storage);
    const names = new Map(signalCatalog().map((o) => [o.value, o.label]));
    return graphKeys.map((k, i) => {
      const s = hub.model.series.get(k);
      return { key: k, label: names.get(k) ?? k, color: i, value: s ? `${s.last.toFixed(2)} ${s.unit}`.trim() : 'no data yet' };
    });
  },

  setGraphKeys: async ([keys], _store, storage) => {
    await setGraphs(storage, keys);
    return ok();
  },

  plotCursor: ([x]) => {
    plotState.cursor = x < 0 ? undefined : x;
    return ok();
  },

  plotReadout: () => plotState.hit,

  importDbcFile: async ([path, bus], _store, storage) => {
    try {
      const text = new TextDecoder().decode(await storage.fs.readFile(path));
      const r = await importDbc(storage, text, bus);
      log('I', 'dbc', `imported ${r.signals} signals in ${r.messages} messages`);
      return r.signals ? ok(`Imported ${r.signals} signals from ${r.messages} messages${r.errors.length ? ` (${r.errors.length} lines skipped)` : ''}.`) : fail('No BO_/SG_ definitions found in that file.');
    } catch (e) {
      return fail(e);
    }
  },

  /* ---------------------------------------------------------------- logging */
  logSessions: async (_args, _store, storage) => {
    const all = await readJson<Meta[]>(storage, `${LOG_DIR}/index.json`, []);
    return all
      .sort((a, b) => b.started - a.started)
      .map((m) => ({
        id: m.id, name: m.name, vehicle: m.vehicle, notes: m.notes, frames: m.frames, dropped: m.dropped,
        when: new Date(m.started).toISOString().replace('T', ' ').slice(0, 19), seconds: Math.round((m.ended - m.started) / 1000),
      }));
  },

  startLogging: ([name, vehicle, notes, bus, ids]) => {
    if (recorder.active) return fail('Already logging.');
    if (!hub.streaming) return fail('Turn on streaming first (the switch in the top bar).');
    const now = Date.now();
    recorder.start({ id: `log-${now.toString(36)}`, name: name.trim() || `Session ${new Date(now).toISOString().slice(0, 16).replace('T', ' ')}`, vehicle, notes, started: now, ended: now, frames: 0, dropped: 0, filter: { bus, ids } });
    log('I', 'log', 'logging started');
    return ok('Logging…');
  },

  stopLogging: async (_args, _store, storage) => {
    const r = recorder.stop(Date.now());
    if (!r) return fail('Not logging.');
    const file = `${LOG_DIR}/${r.session.id}.bin`;
    await writeText(storage, file, packFrames(r.frames));
    await writeText(storage, `${LOG_DIR}/${r.session.id}.gaps.json`, JSON.stringify(r.gaps));
    const all = await readJson<Meta[]>(storage, `${LOG_DIR}/index.json`, []);
    await writeJson(storage, `${LOG_DIR}/index.json`, [...all, { ...r.session, file }]);
    log('I', 'log', `saved ${r.frames.length} frames (${r.session.dropped} dropped)`);
    return ok(`Saved ${r.frames.length} frames.`);
  },

  exportSession: async ([id, format], _store, storage) => {
    const all = await readJson<Meta[]>(storage, `${LOG_DIR}/index.json`, []);
    const m = all.find((x) => x.id === id);
    if (!m) return fail('Session not found.');
    const fmt = LOG_FORMATS.find((f) => f.id === format) ?? LOG_FORMATS[0]!;
    const frames = unpackFrames(new Uint8Array(await storage.fs.readFile(m.file)));
    const gaps = await readJson<{ index: number; dropped: number }[]>(storage, `${LOG_DIR}/${m.id}.gaps.json`, []);
    const safe = m.name.replace(/[^\w.-]+/g, '_').slice(0, 60);
    const path = `${EXPORTS}/${safe}-${fmt.id}.${fmt.ext}`;
    await writeText(storage, path, exportLog(fmt.id as LogFormat, frames, gaps, new Date(m.started)));
    return ok(path);
  },

  deleteSession: async ([id], _store, storage) => {
    const all = await readJson<Meta[]>(storage, `${LOG_DIR}/index.json`, []);
    const m = all.find((x) => x.id === id);
    if (m) await storage.fs.rm(m.file).catch(() => undefined);
    await writeJson(storage, `${LOG_DIR}/index.json`, all.filter((x) => x.id !== id));
    return ok();
  },
};
