// Live → heat map and ID detail.
import { decodeSignal, fmt, type Frame, heatLayout, hex, idKey, RuleAction, RuleDir, sigKey, type SignalDef } from '../core/index.ts';
import type { Sources } from '../app.contract.d.ts';
import { client, hub, log } from './hub.ts';
import { fail, ok } from './connect.ts';
import { addSignal, ensureSignals, graphKeys, setGraphs } from './signalstore.ts';
import { heat, pickHeat } from './surfaces.ts';

const ago = (ms: number) => (ms < 1000 ? `${Math.round(ms)} ms ago` : ms < 60_000 ? `${(ms / 1000).toFixed(1)} s ago` : `${Math.round(ms / 60_000)} min ago`);

export const liveSources: Pick<Sources, 'heatInfo' | 'pickId' | 'idDetail' | 'defineSignal' | 'graphByte' | 'blockId'> = {
  heatInfo: ([bus, sort, search]) => {
    const l = heatLayout(hub.model, heat.width || 800, { bus, sort: sort as 'id', search });
    return { count: l.cells.length, height: Math.max(240, Math.ceil(l.height)) };
  },

  pickId: ([x, y]) => pickHeat(x, y),

  idDetail: async ([key], _store, storage) => {
    await ensureSignals(storage);
    const e = hub.model.ids.get(key);
    if (!e) return { found: false, key, title: '', ext: false, fd: false, bus: '', tx: false, blocked: 0, stats: [], history: [], signals: [], bytes: 0 };
    const now = Date.now();
    const f: Frame = { tsUs: 0, bus: e.bus as 0 | 1, id: e.id, flags: e.ext ? 1 : 0, data: e.data };
    const signals = hub.signals.all
      .filter((d) => d.id === e.id && d.ext === e.ext && (d.bus < 0 || d.bus === e.bus))
      .map((d) => {
        const v = decodeSignal(f, d);
        return { key: sigKey(d), name: d.name, value: v === undefined ? '—' : `${fmt(v)} ${d.unit}`.trim(), graphed: graphKeys.includes(sigKey(d)) };
      });
    return {
      found: true,
      key,
      title: e.id.toString(16).toUpperCase().padStart(e.ext ? 8 : 3, '0'),
      ext: e.ext,
      fd: e.fd,
      bus: e.bus ? 'CAN2 · tool' : 'CAN1 · vehicle',
      tx: e.tx,
      blocked: e.blocked,
      bytes: e.data.length,
      stats: [
        { k: 'Count', v: String(e.count) },
        { k: 'Rate', v: `${e.rate.toFixed(1)} /s` },
        { k: 'Period', v: e.periodMs ? `${e.periodMs.toFixed(1)} ms` : '—' },
        { k: 'Jitter', v: e.jitterMs ? `±${e.jitterMs.toFixed(2)} ms` : '—' },
        { k: 'Last seen', v: ago(now - e.lastSeen) },
        { k: 'Length', v: `${e.data.length} bytes` },
      ],
      history: e.history
        .slice(-16)
        .reverse()
        .map((h, i) => ({ id: `${h.t}-${i}`, time: ago(now - h.t), data: hex(h.data, ' ') })),
      signals,
    };
  },

  defineSignal: async ([key, name, start, length, littleEndian, signed, factor, offset, unit], _store, storage) => {
    const e = hub.model.ids.get(key);
    if (!e) return fail('That ID is gone; pick it again.');
    if (!name.trim()) return fail('Give the signal a name.');
    if (length < 1 || length > 64 || start < 0 || start > 511) return fail('Start bit 0–511 and length 1–64.');
    const d: SignalDef = { name: name.trim(), id: e.id, ext: e.ext, bus: e.bus, start, length, littleEndian, signed, factor, offset, unit: unit.trim(), source: 'manual' };
    const k = await addSignal(storage, d);
    await setGraphs(storage, [...graphKeys, k]);
    log('I', 'signal', `defined ${d.name} on ${e.id.toString(16)}`);
    return ok(`${d.name} defined and added to Graphs.`);
  },

  graphByte: async ([key, byte], _store, storage) => {
    const e = hub.model.ids.get(key);
    if (!e) return fail('That ID is gone; pick it again.');
    const name = `${e.id.toString(16).toUpperCase()}[${byte}]`;
    const k = await addSignal(storage, { name, id: e.id, ext: e.ext, bus: e.bus, start: byte * 8, length: 8, littleEndian: true, signed: false, factor: 1, offset: 0, unit: '', source: 'manual' });
    await setGraphs(storage, [...graphKeys, k]);
    return ok(`Byte ${byte} of ${e.id.toString(16).toUpperCase()} is on the Graphs screen.`);
  },

  blockId: async ([key]) => {
    const e = hub.model.ids.get(key);
    if (!e) return fail('That ID is gone; pick it again.');
    try {
      const c = client();
      const rs = await c.rules();
      const id = Math.max(0, ...rs.rules.map((r) => r.id)) + 1;
      const dir = e.bus === 1 ? RuleDir.DIR_T2V : RuleDir.DIR_V2T;
      const rule = { id, dir, action: RuleAction.RULE_BLOCK, enabled: true, ext: e.ext, canId: e.id, mask: e.ext ? 0x1fffffff : 0x7ff, matchPayload: false, isotpOffset: false, payloadOffset: 0, payloadValue: 0, payloadMask: 0, hits: 0, label: `Block ${e.id.toString(16).toUpperCase()}` };
      await c.setRules({ defaultAction: rs.defaultAction, rules: [...rs.rules, rule as never] });
      log('I', 'rules', `blocking ${e.id.toString(16)} ${dir === RuleDir.DIR_T2V ? 'tool → vehicle' : 'vehicle → tool'}`);
      return ok(`Blocking ${e.id.toString(16).toUpperCase()} (${dir === RuleDir.DIR_T2V ? 'tool → vehicle' : 'vehicle → tool'}). Undo it on the Rules screen.`);
    } catch (err) {
      return fail(err);
    }
  },
};

export { idKey };
