// The shell's sources: the 10 Hz snapshot (which also pumps the link), the
// developer log, the streaming switch and the inspector's tabs.
import type { Sources } from '../app.contract.d.ts';
import { fmt } from '../core/index.ts';
import { client, hub, pumpHub, setStream, snapshot } from './hub.ts';
import { ok, fail } from './connect.ts';

const LEVEL = ['E', 'W', 'I', 'D', 'V'];
const two = (n: number) => String(n).padStart(2, '0');
const clock = (t: number) => {
  const d = new Date(t);
  return `${two(d.getHours())}:${two(d.getMinutes())}:${two(d.getSeconds())}.${String(d.getMilliseconds()).padStart(3, '0')}`;
};

export const shellSources: Pick<Sources, 'liveState' | 'logRows' | 'setStreaming' | 'clearLogs' | 'latestSignals' | 'ruleHits'> = {
  liveState: ([seq], store) => {
    pumpHub(store);
    return snapshot(seq);
  },

  logRows: ([_tick, filter]) => {
    const q = filter.trim().toLowerCase();
    const rows = [];
    const logs = hub.model.logs;
    for (let i = logs.length - 1; i >= 0 && rows.length < 200; i--) {
      const l = logs.at(i)!;
      if (q && !`${l.tag} ${l.msg}`.toLowerCase().includes(q)) continue;
      rows.push({ id: String(logs.total - logs.length + i), time: clock(l.t), level: LEVEL[l.level] ?? 'I', tag: l.tag, msg: l.msg });
    }
    return rows.reverse();
  },

  setStreaming: async ([on]) => {
    try {
      await setStream(on);
      return ok(on ? 'Streaming frames' : 'Stopped streaming frames');
    } catch (e) {
      return fail(e);
    }
  },

  clearLogs: () => {
    hub.model.logs.clear();
    hub.logSeq++;
    return ok();
  },

  latestSignals: () =>
    [...hub.model.series.values()].slice(0, 40).map((s) => ({ k: s.name, v: `${fmt(s.last)} ${s.unit}`.trim() })),

  ruleHits: async () => {
    if (hub.conn?.link !== 'ready') return [];
    const r = await client().rules();
    return r.rules.filter((x) => x.enabled).map((x) => ({ k: x.label || `rule ${x.id}`, v: `${x.hits}` }));
  },
};
