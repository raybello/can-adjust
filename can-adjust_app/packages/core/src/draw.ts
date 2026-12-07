/**
 * Canvas 2D drawing for the apps: heat map, time plots, gauges and sparklines.
 * Uses only the CanvasRenderingContext2D subset every Exact host implements,
 * typed structurally so tests can pass a recording fake.
 */
import type { IdEntry, LiveModel, Series } from "./live.ts";

export interface Ctx2D {
  fillStyle: string | CanvasGradient | CanvasPattern;
  strokeStyle: string | CanvasGradient | CanvasPattern;
  lineWidth: number;
  font: string;
  textAlign: CanvasTextAlign;
  textBaseline: CanvasTextBaseline;
  globalAlpha: number;
  fillRect(x: number, y: number, w: number, h: number): void;
  strokeRect(x: number, y: number, w: number, h: number): void;
  clearRect(x: number, y: number, w: number, h: number): void;
  fillText(t: string, x: number, y: number): void;
  beginPath(): void;
  moveTo(x: number, y: number): void;
  lineTo(x: number, y: number): void;
  arc(x: number, y: number, r: number, a0: number, a1: number): void;
  stroke(): void;
  fill(): void;
  save(): void;
  restore(): void;
}

export const THEME = {
  bg: "#0d1117",
  panel: "#161b22",
  grid: "#21262d",
  text: "#e6edf3",
  dim: "#7d8590",
  accent: "#2f81f7",
  green: "#3fb950",
  orange: "#d29922",
  red: "#f85149",
  series: ["#2f81f7", "#3fb950", "#d29922", "#f85149", "#a371f7", "#39c5cf", "#db61a2", "#e3b341"],
};

/* ------------------------------------------------------------------ heat map */
export interface HeatLayout {
  cols: number;
  cellW: number;
  cellH: number;
  header: number;
  /** cells in draw order, with their position */
  cells: { e: IdEntry; x: number; y: number }[];
  /** bus section headers */
  sections: { bus: number; y: number; count: number }[];
  height: number;
}

export interface HeatOptions {
  bus?: number; // -1/undefined both
  sort?: "id" | "rate" | "recent";
  search?: string;
  selected?: string;
  cellW?: number;
  cellH?: number;
}

export function heatLayout(model: LiveModel, width: number, o: HeatOptions = {}): HeatLayout {
  const cellW0 = o.cellW ?? 58;
  const cellH = o.cellH ?? 34;
  const header = 20;
  const cols = Math.max(1, Math.floor(width / cellW0));
  const cellW = width / cols;
  const cells: HeatLayout["cells"] = [];
  const sections: HeatLayout["sections"] = [];
  let y = 0;
  const buses = o.bus === undefined || o.bus < 0 ? [0, 1] : [o.bus];
  for (const bus of buses) {
    const list = model.sortedIds({ bus, sort: o.sort, search: o.search });
    if (!list.length && buses.length > 1) continue;
    sections.push({ bus, y, count: list.length });
    y += header;
    list.forEach((e, i) => cells.push({ e, x: (i % cols) * cellW, y: y + Math.floor(i / cols) * cellH }));
    y += Math.ceil(list.length / cols) * cellH + 6;
  }
  return { cols, cellW, cellH, header, cells, sections, height: y };
}

export function heatHit(l: HeatLayout, x: number, y: number): IdEntry | undefined {
  for (const c of l.cells) if (x >= c.x && x < c.x + l.cellW && y >= c.y && y < c.y + l.cellH) return c.e;
  return undefined;
}

/** hue from rate: slow (blue) -> fast (red), log scale 0.1..1000 Hz */
/**
 * `rgb(r, g, b)` for a hue in degrees and saturation/lightness in percent. Canvas colours are
 * written as rgb(): Exact's native canvas ignored these cells' `hsl()` strings on iOS, so each
 * fill kept the previous colour (white) and the heat map drew all white.
 */
export function hslRgb(h: number, s: number, l: number): string {
  const S = Math.max(0, Math.min(100, s)) / 100, L = Math.max(0, Math.min(100, l)) / 100;
  const k = (n: number) => (n + (((h % 360) + 360) % 360) / 30) % 12;
  const a = S * Math.min(L, 1 - L);
  const f = (n: number) => Math.round(255 * (L - a * Math.max(-1, Math.min(k(n) - 3, 9 - k(n), 1))));
  return `rgb(${f(0)}, ${f(8)}, ${f(4)})`;
}

export function rateHue(rate: number): number {
  const t = Math.max(0, Math.min(1, (Math.log10(Math.max(rate, 0.1)) + 1) / 4));
  return Math.round(210 - t * 210);
}

export function drawHeatMap(ctx: Ctx2D, l: HeatLayout, w: number, h: number, now: number, o: HeatOptions = {}, scrollY = 0): void {
  ctx.fillStyle = THEME.bg;
  ctx.fillRect(0, 0, w, h);
  ctx.textBaseline = "alphabetic";
  for (const s of l.sections) {
    const y = s.y - scrollY;
    if (y > h || y + l.header < 0) continue;
    ctx.fillStyle = THEME.dim;
    ctx.font = "11px -apple-system, system-ui, sans-serif";
    ctx.textAlign = "left";
    ctx.fillText(`${s.bus === 0 ? "CAN1 · vehicle" : "CAN2 · scan tool"}  ${s.count} IDs`, 4, y + 14);
  }
  ctx.font = "11px ui-monospace, Menlo, monospace";
  for (const { e, x, y: y0 } of l.cells) {
    const y = y0 - scrollY;
    if (y > h || y + l.cellH < 0) continue;
    const age = Math.min(1, (now - e.lastSeen) / 5000);
    const light = 10 + (1 - age) * 30;
    ctx.fillStyle = hslRgb(rateHue(e.rate), age >= 1 ? 10 : 65, light);
    ctx.fillRect(x + 1, y + 1, l.cellW - 2, l.cellH - 2);
    // changed bytes pulse: one tick per byte along the bottom edge
    const n = Math.min(8, e.data.length);
    const bw = (l.cellW - 6) / 8;
    for (let i = 0; i < n; i++) {
      const p = Math.max(0, 1 - (now - (e.byteChangedAt[i] ?? 0)) / 400);
      ctx.fillStyle = p > 0 ? `rgba(255,255,255,${0.25 + p * 0.75})` : "rgba(255,255,255,0.12)";
      ctx.fillRect(x + 3 + i * bw, y + l.cellH - 6, bw - 1, 3);
    }
    ctx.fillStyle = age >= 1 ? THEME.dim : THEME.text;
    ctx.textAlign = "center";
    ctx.fillText(e.id.toString(16).toUpperCase().padStart(e.ext ? 8 : 3, "0").slice(e.ext ? 0 : -3), x + l.cellW / 2, y + 16);
    if (e.key === o.selected) {
      ctx.strokeStyle = THEME.accent;
      ctx.lineWidth = 2;
      ctx.strokeRect(x + 1, y + 1, l.cellW - 2, l.cellH - 2);
    }
  }
  if (!l.cells.length) {
    ctx.fillStyle = THEME.dim;
    ctx.textAlign = "center";
    ctx.font = "13px -apple-system, system-ui, sans-serif";
    ctx.fillText("No frames yet. Connect a device and start streaming.", w / 2, h / 2);
  }
}

/* ------------------------------------------------------------------ bit flips */
export function drawBits(ctx: Ctx2D, e: IdEntry | undefined, w: number, h: number, now: number): void {
  ctx.fillStyle = THEME.panel;
  ctx.fillRect(0, 0, w, h);
  if (!e) return;
  const bytes = Math.max(1, Math.min(8, e.data.length));
  const cw = w / 8, ch = h / bytes;
  let maxFlip = 1;
  for (let i = 0; i < bytes * 8; i++) maxFlip = Math.max(maxFlip, e.flips[i]!);
  ctx.font = "9px ui-monospace, Menlo, monospace";
  ctx.textAlign = "center";
  for (let byte = 0; byte < bytes; byte++)
    for (let bit = 0; bit < 8; bit++) {
      const on = ((e.data[byte] ?? 0) & (0x80 >> bit)) !== 0;
      const flips = e.flips[byte * 8 + bit]!;
      const recent = Math.max(0, 1 - (now - (e.byteChangedAt[byte] ?? 0)) / 400);
      const heat = flips / maxFlip;
      ctx.fillStyle = flips ? hslRgb(30 - heat * 30, 80, 18 + heat * 32 + recent * 10) : THEME.grid;
      ctx.fillRect(bit * cw + 1, byte * ch + 1, cw - 2, ch - 2);
      ctx.fillStyle = on ? THEME.text : THEME.dim;
      ctx.fillText(on ? "1" : "0", bit * cw + cw / 2, byte * ch + ch / 2 + 3);
    }
}

/* ------------------------------------------------------------------ time plot */
export interface PlotOptions {
  windowMs: number;
  /** right edge time; undefined = follow live (latest sample) */
  end?: number;
  cursor?: number; // x in px, or undefined
  title?: boolean;
}

export function plotRange(series: Series[], o: PlotOptions, now: number): { t0: number; t1: number } {
  let t1 = o.end ?? now;
  if (o.end === undefined) for (const s of series) if (s.t.length) t1 = Math.max(t1, s.t.at(s.t.length - 1)!);
  return { t0: t1 - o.windowMs, t1 };
}

export function drawPlot(ctx: Ctx2D, series: Series[], w: number, h: number, now: number, o: PlotOptions): { t: number; values: { key: string; v: number }[] } | undefined {
  ctx.fillStyle = THEME.bg;
  ctx.fillRect(0, 0, w, h);
  const padL = 44, padB = 18, padT = 8;
  const pw = w - padL - 8, ph = h - padB - padT;
  ctx.strokeStyle = THEME.grid;
  ctx.lineWidth = 1;
  for (let i = 0; i <= 4; i++) {
    const y = padT + (ph * i) / 4;
    ctx.beginPath();
    ctx.moveTo(padL, y);
    ctx.lineTo(padL + pw, y);
    ctx.stroke();
  }
  if (!series.length) {
    ctx.fillStyle = THEME.dim;
    ctx.textAlign = "center";
    ctx.font = "13px -apple-system, system-ui, sans-serif";
    ctx.fillText("Add a signal to plot it.", w / 2, h / 2);
    return undefined;
  }
  const { t0, t1 } = plotRange(series, o, now);
  const X = (t: number) => padL + ((t - t0) / (t1 - t0)) * pw;
  let hit: { t: number; values: { key: string; v: number }[] } | undefined;
  const tc = o.cursor !== undefined ? t0 + ((o.cursor - padL) / pw) * (t1 - t0) : undefined;
  if (tc !== undefined) hit = { t: tc, values: [] };
  series.forEach((s, si) => {
    let lo = Infinity, hi = -Infinity;
    for (let i = 0; i < s.t.length; i++) {
      const t = s.t.at(i)!;
      if (t < t0 || t > t1) continue;
      const v = s.v.at(i)!;
      lo = Math.min(lo, v);
      hi = Math.max(hi, v);
    }
    if (lo === Infinity) {
      lo = s.min;
      hi = s.max;
    }
    if (hi - lo < 1e-9) {
      hi += 1;
      lo -= 1;
    }
    const Y = (v: number) => padT + ph - ((v - lo) / (hi - lo)) * ph;
    ctx.strokeStyle = THEME.series[si % THEME.series.length]!;
    ctx.lineWidth = 1.5;
    ctx.beginPath();
    let started = false, best = Infinity, bestV = NaN;
    for (let i = 0; i < s.t.length; i++) {
      const t = s.t.at(i)!;
      if (t < t0 - 1000 || t > t1) continue;
      const x = X(t), y = Y(s.v.at(i)!);
      if (!started) ctx.moveTo(x, y);
      else ctx.lineTo(x, y);
      started = true;
      if (tc !== undefined && Math.abs(t - tc) < best) {
        best = Math.abs(t - tc);
        bestV = s.v.at(i)!;
      }
    }
    ctx.stroke();
    if (hit && !Number.isNaN(bestV)) hit.values.push({ key: s.key, v: bestV });
    if (si === 0) {
      ctx.fillStyle = THEME.dim;
      ctx.font = "10px ui-monospace, Menlo, monospace";
      ctx.textAlign = "right";
      ctx.fillText(fmt(hi), padL - 4, padT + 8);
      ctx.fillText(fmt(lo), padL - 4, padT + ph);
    }
  });
  ctx.fillStyle = THEME.dim;
  ctx.textAlign = "left";
  ctx.fillText(`-${(o.windowMs / 1000).toFixed(0)} s`, padL, h - 4);
  ctx.textAlign = "right";
  ctx.fillText(o.end === undefined ? "live" : "paused", padL + pw, h - 4);
  if (o.cursor !== undefined && o.cursor >= padL) {
    ctx.strokeStyle = THEME.text;
    ctx.globalAlpha = 0.5;
    ctx.beginPath();
    ctx.moveTo(o.cursor, padT);
    ctx.lineTo(o.cursor, padT + ph);
    ctx.stroke();
    ctx.globalAlpha = 1;
  }
  return hit;
}

export const fmt = (v: number) => (Math.abs(v) >= 1000 ? v.toFixed(0) : Math.abs(v) >= 10 ? v.toFixed(1) : v.toFixed(2));

/* ------------------------------------------------------------------ widgets */
export function drawGauge(ctx: Ctx2D, v: number, min: number, max: number, w: number, h: number, color = THEME.accent): void {
  ctx.fillStyle = THEME.panel;
  ctx.fillRect(0, 0, w, h);
  const r = Math.min(w / 2, h) * 0.85, cx = w / 2, cy = h * 0.92;
  const a0 = Math.PI, a1 = 2 * Math.PI;
  const t = Math.max(0, Math.min(1, (v - min) / (max - min || 1)));
  ctx.lineWidth = Math.max(6, r * 0.14);
  ctx.strokeStyle = THEME.grid;
  ctx.beginPath();
  ctx.arc(cx, cy, r, a0, a1);
  ctx.stroke();
  ctx.strokeStyle = color;
  ctx.beginPath();
  ctx.arc(cx, cy, r, a0, a0 + (a1 - a0) * t);
  ctx.stroke();
}

export function drawSpark(ctx: Ctx2D, s: Series | undefined, w: number, h: number, color = THEME.accent, bars = false): void {
  ctx.fillStyle = THEME.panel;
  ctx.fillRect(0, 0, w, h);
  if (!s || s.v.length < 2) return;
  const n = Math.min(s.v.length, bars ? 24 : 300);
  const vals = s.v.last(n);
  let lo = Math.min(...vals), hi = Math.max(...vals);
  if (hi - lo < 1e-9) {
    hi += 1;
    lo -= 1;
  }
  ctx.strokeStyle = ctx.fillStyle = color;
  if (bars) {
    const bw = w / n;
    vals.forEach((v, i) => {
      const bh = ((v - lo) / (hi - lo)) * (h - 4) + 2;
      ctx.fillRect(i * bw + 1, h - bh, bw - 2, bh);
    });
    return;
  }
  ctx.lineWidth = 1.5;
  ctx.beginPath();
  vals.forEach((v, i) => {
    const x = (i / (n - 1)) * w, y = h - 2 - ((v - lo) / (hi - lo)) * (h - 4);
    if (i) ctx.lineTo(x, y);
    else ctx.moveTo(x, y);
  });
  ctx.stroke();
}
