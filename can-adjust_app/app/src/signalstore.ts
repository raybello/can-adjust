// Signal definitions (manual and DBC imports) and the graph selection, kept in app files.
import { parseDbc, type SignalDef, sigKey } from '../core/index.ts';
import type { Storage } from '../app.contract.d.ts';
import { hub } from './hub.ts';
import { readJson, writeJson } from './files.ts';

const SIGNALS = 'app:/data/signals.json';
const GRAPHS = 'app:/data/graphs.json';
let loaded = false;
export let graphKeys: string[] = [];

export async function ensureSignals(storage: Storage): Promise<void> {
  if (loaded) return;
  loaded = true;
  for (const d of await readJson<SignalDef[]>(storage, SIGNALS, [])) hub.signals.add(d);
  graphKeys = await readJson<string[]>(storage, GRAPHS, []);
}

export async function saveSignals(storage: Storage): Promise<void> {
  await writeJson(storage, SIGNALS, hub.signals.all);
}

export async function addSignal(storage: Storage, d: SignalDef): Promise<string> {
  await ensureSignals(storage);
  hub.signals.add(d);
  await saveSignals(storage);
  return sigKey(d);
}

export async function importDbc(storage: Storage, text: string, bus: number): Promise<{ messages: number; signals: number; errors: string[] }> {
  await ensureSignals(storage);
  const r = parseDbc(text, bus);
  let n = 0;
  for (const m of r.messages)
    for (const s of m.signals) {
      hub.signals.add(s);
      n++;
    }
  await saveSignals(storage);
  return { messages: r.messages.length, signals: n, errors: r.errors };
}

export async function setGraphs(storage: Storage, keys: string[]): Promise<void> {
  await ensureSignals(storage);
  graphKeys = [...new Set(keys)];
  await writeJson(storage, GRAPHS, graphKeys);
}
