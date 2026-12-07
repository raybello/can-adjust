// Canvas surfaces, drawn straight from the live model every display frame
// (plan §5.4: per-frame data never crosses into Contract).
import { type Ctx2D, drawBits, drawGauge, drawHeatMap, drawPlot, drawSpark, fmt, heatHit, type HeatLayout, heatLayout, type HeatOptions, THEME } from '../core/index.ts';
import { hub } from './hub.ts';
import { widgetDefs } from './dashboard.ts';

export const surfaces = { heat: 4, bits: 1, plot: 3, widget: 2 };

/** what the last heat-map draw laid out, for taps */
export const heat = { layout: undefined as HeatLayout | undefined, scroll: 0, width: 0 };
export const plotState = { cursor: undefined as number | undefined, hit: '' };

export function pickHeat(x: number, y: number): string {
  if (!heat.layout) return '';
  return heatHit(heat.layout, x, y + heat.scroll)?.key ?? '';
}

type Frame = { width: number; height: number };

export function drawSurface(surface: string, args: unknown, ctx0: unknown, frame: Frame): boolean {
  const ctx = ctx0 as Ctx2D;
  const a = args as unknown[];
  const now = Date.now();
  const w = frame.width, h = frame.height;
  switch (surface) {
    case 'heat': {
      const [bus, sort, search, selected] = a as [number, string, string, string];
      const o: HeatOptions = { bus, sort: sort as HeatOptions['sort'], search, selected };
      const l = heatLayout(hub.model, w, o);
      heat.layout = l;
      heat.width = w;
      heat.scroll = Math.max(0, Math.min(heat.scroll, l.height - h));
      drawHeatMap(ctx, l, w, h, now, o, heat.scroll);
      return true;
    }
    case 'bits': {
      const [key] = a as [string];
      drawBits(ctx, hub.model.ids.get(key), w, h, now);
      return true;
    }
    case 'plot': {
      const [keys, windowS, paused] = a as [string[], number, boolean];
      const series = keys.map((k) => hub.model.series.get(k)).filter((s) => !!s);
      const end = paused ? (plotPausedAt ??= now) : ((plotPausedAt = undefined), undefined);
      const hit = drawPlot(ctx, series, w, h, now, { windowMs: windowS * 1000, end, cursor: plotState.cursor });
      plotState.hit = hit ? hit.values.map((v) => `${hub.model.series.get(v.key)?.name ?? v.key} ${fmt(v.v)}`).join(' · ') : '';
      return true;
    }
    case 'widget': {
      const [id, kind] = a as [string, string];
      const def = widgetDefs.find((d) => d.id === id);
      const s = def ? hub.model.series.get(def.key) : undefined;
      if (kind === 'gauge') drawGauge(ctx, s?.last ?? def?.min ?? 0, def?.min ?? 0, def?.max ?? 100, w, h, THEME.accent);
      else drawSpark(ctx, s, w, h, THEME.green, kind === 'bar');
      return true;
    }
  }
  return false;
}

let plotPausedAt: number | undefined;
