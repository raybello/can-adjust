// Dashboard: user-configurable widgets bound to signals (OBD PIDs, DBC or
// manual signals), kept in app:/data/dashboard.json; device mode switching.
import { fmt, Mode, PIDS, sigKey } from '../core/index.ts';
import type { Sources, Storage } from '../app.contract.d.ts';
import { client, hub, log } from './hub.ts';
import { fail, ok } from './connect.ts';
import { readJson, writeJson } from './files.ts';

export type WidgetDef = { id: string; kind: 'gauge' | 'number' | 'spark' | 'bar'; key: string; title: string; min: number; max: number };
const FILE = 'app:/data/dashboard.json';
export let widgetDefs: WidgetDef[] = [];
let loaded = false;

async function load(storage: Storage): Promise<WidgetDef[]> {
  if (!loaded) {
    widgetDefs = await readJson<WidgetDef[]>(storage, FILE, []);
    loaded = true;
  }
  return widgetDefs;
}

/** Every signal a widget or graph can bind to. */
export function signalCatalog(): { value: string; label: string }[] {
  const out = new Map<string, string>();
  for (const s of hub.model.series.values()) out.set(s.key, `${s.name}${s.unit ? ` (${s.unit})` : ''}`);
  for (const d of hub.signals.all) out.set(sigKey(d), `${d.name} · ${d.id.toString(16).toUpperCase()}${d.unit ? ` (${d.unit})` : ''}`);
  for (const p of PIDS) {
    const k = `pid:${p.pid.toString(16)}`;
    if (!out.has(k)) out.set(k, `PID ${p.pid.toString(16).toUpperCase().padStart(2, '0')} ${p.name} (${p.unit})`);
  }
  return [...out].map(([value, label]) => ({ value, label }));
}

function range(key: string): { min: number; max: number } {
  if (key.startsWith('pid:')) {
    const p = PIDS.find((x) => x.pid === parseInt(key.slice(4), 16));
    return { min: p?.min ?? 0, max: p?.max ?? 100 };
  }
  const d = hub.signals.all.find((x) => sigKey(x) === key);
  return { min: d?.min ?? 0, max: d?.max && d.max > (d.min ?? 0) ? d.max : 255 };
}

const MODES: Record<string, Mode> = { idle: Mode.IDLE, pass: Mode.PASS_THROUGH, scanner: Mode.SCANNER, learn: Mode.LEARN };

export const dashboardSources: Pick<Sources, 'widgets' | 'signalOptions' | 'addWidget' | 'removeWidget' | 'setDeviceMode'> = {
  widgets: async (_args, _store, storage) =>
    (await load(storage)).map((w) => {
      const s = hub.model.series.get(w.key);
      return { id: w.id, kind: w.kind, title: w.title, value: s ? fmt(s.last) : '—', unit: s?.unit ?? '', key: w.key, live: !!s };
    }),

  signalOptions: () => signalCatalog(),

  addWidget: async ([kind, key, title], _store, storage) => {
    const all = await load(storage);
    if (!key) return fail('Choose a signal.');
    const label = title.trim() || signalCatalog().find((o) => o.value === key)?.label || key;
    const id = `w${Date.now().toString(36)}${all.length}`;
    widgetDefs = [...all, { id, kind: kind as WidgetDef['kind'], key, title: label, ...range(key) }];
    await writeJson(storage, FILE, widgetDefs);
    return ok(`Added ${label}.`);
  },

  removeWidget: async ([id], _store, storage) => {
    widgetDefs = (await load(storage)).filter((w) => w.id !== id);
    await writeJson(storage, FILE, widgetDefs);
    return ok();
  },

  setDeviceMode: async ([mode]) => {
    try {
      await client().setMode(MODES[mode] ?? Mode.IDLE);
      log('I', 'mode', `requested ${mode}`);
      return ok();
    } catch (e) {
      return fail(e);
    }
  },
};
