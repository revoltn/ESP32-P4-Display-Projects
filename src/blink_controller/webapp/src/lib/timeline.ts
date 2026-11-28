// The Timeline page, pure parts: the range and its maths, the address-bar state, the one colour mapping, the
// time scale and its ticks, and how a camera's events become bars and clusters. Nothing here touches React, the
// network or the clock (callers pass `now`), so all of it is unit tested. pages/Timeline.tsx wires it up.

import type { HubEvent, TimelineEvent } from '../api/types';
import { capitalize, labelText } from './alerts';
import { dateKey, duration, partsInZone, shiftDay, todayInZone, zonedDayStart, zonedWallToEpoch, type Parts } from './time';

// ---- the range ---------------------------------------------------------------------------------------

/** Epoch seconds, `from` inclusive, `to` exclusive. */
export interface Range {
  from: number;
  to: number;
}

export const MIN_SPAN_S = 5 * 60;
export const MAX_SPAN_S = 31 * 86400;
export const DEFAULT_SPAN_S = 86400;

export function span(r: Range): number {
  return r.to - r.from;
}

/** Keep the span between 5 minutes and 31 days, around the middle; whole seconds. */
export function clampRange(r: Range): Range {
  let { from, to } = r;
  if (!Number.isFinite(from) || !Number.isFinite(to)) return { from: 0, to: DEFAULT_SPAN_S };
  if (to < from) [from, to] = [to, from];
  const s = to - from;
  if (s < MIN_SPAN_S || s > MAX_SPAN_S) {
    const mid = (from + to) / 2;
    const want = Math.min(MAX_SPAN_S, Math.max(MIN_SPAN_S, s));
    from = mid - want / 2;
    to = mid + want / 2;
  }
  from = Math.round(from);
  return { from, to: from + Math.round(to - from) };
}

/** Zoom by `factor` (below 1 = in) keeping `anchor` (epoch s) at the same place on screen. */
export function zoomRange(r: Range, factor: number, anchor: number = (r.from + r.to) / 2): Range {
  const s = span(r);
  const want = Math.min(MAX_SPAN_S, Math.max(MIN_SPAN_S, s * factor));
  const frac = s > 0 ? Math.min(1, Math.max(0, (anchor - r.from) / s)) : 0.5;
  const from = anchor - frac * want;
  return clampRange({ from, to: from + want });
}

export function panRange(r: Range, deltaS: number): Range {
  return clampRange({ from: r.from + deltaS, to: r.to + deltaS });
}

/** The previous or next stretch of the same length. */
export function stepRange(r: Range, dir: -1 | 1): Range {
  return panRange(r, dir * span(r));
}

/** The same length, ending now. */
export function endingAt(spanS: number, now: number): Range {
  return clampRange({ from: now - spanS, to: now });
}

/** A range that holds `t`, keeping the length: `t` goes to the middle. */
export function centreOn(r: Range, t: number): Range {
  const s = span(r);
  return clampRange({ from: t - s / 2, to: t + s / 2 });
}

export function contains(outer: Range, inner: Range): boolean {
  return inner.from >= outer.from && inner.to <= outer.to;
}

export function overlaps(e: Pick<TimelineEvent, 'start' | 'end'>, r: Range): boolean {
  return e.start < r.to && Math.max(e.end, e.start) >= r.from;
}

/** What to ask the hub for: the range and a quarter more each side (so panning does not refetch), at most 31 days. */
export function fetchWindow(r: Range): Range {
  const s = span(r);
  const pad = Math.max(0, Math.min(s / 4, (MAX_SPAN_S - s) / 2));
  return { from: Math.floor(r.from - pad), to: Math.ceil(r.to + pad) };
}

export type Preset = '1h' | '6h' | '24h' | '3d' | '7d' | 'today' | 'yesterday';

export const PRESETS: { id: Preset; label: string; spanS?: number }[] = [
  { id: '1h', label: '1 h', spanS: 3600 },
  { id: '6h', label: '6 h', spanS: 6 * 3600 },
  { id: '24h', label: '24 h', spanS: 86400 },
  { id: '3d', label: '3 d', spanS: 3 * 86400 },
  { id: '7d', label: '7 d', spanS: 7 * 86400 },
  { id: 'today', label: 'Today' },
  { id: 'yesterday', label: 'Yesterday' },
];

/** The last hour, day, ... (these follow now), or today / yesterday as calendar days in the hub's zone. */
export function presetRange(p: Preset, now: number, timeZone: string): { range: Range; follow: boolean } {
  const preset = PRESETS.find((x) => x.id === p)!;
  if (preset.spanS) return { range: endingAt(preset.spanS, now), follow: true };
  const today = todayInZone(timeZone, now);
  const day = p === 'today' ? today : shiftDay(today, -1);
  return { range: { from: zonedDayStart(day, timeZone), to: zonedDayStart(shiftDay(day, 1), timeZone) }, follow: false };
}

/** Which preset (if any) the range is, for the pressed button. */
export function activePreset(r: Range, follow: boolean, now: number, timeZone: string): Preset | null {
  for (const p of PRESETS) {
    const want = presetRange(p.id, now, timeZone);
    if (want.follow !== follow) continue;
    if (follow ? span(r) === p.spanS : r.from === want.range.from && r.to === want.range.to) return p.id;
  }
  return null;
}

// ---- the address bar -------------------------------------------------------------------------------

export type Colour = 'blue' | 'green' | 'yellow' | 'grey';
export type What = 'person' | 'vehicle' | 'animal' | 'doorbell' | 'nothing';

export const WHATS: { id: What; label: string }[] = [
  { id: 'person', label: 'Person' },
  { id: 'vehicle', label: 'Vehicle' },
  { id: 'animal', label: 'Animal' },
  { id: 'doorbell', label: 'Doorbell' },
  { id: 'nothing', label: 'Nothing' },
];

export interface TimelineView {
  range: Range;
  /** The range ends now and slides along with the clock. */
  follow: boolean;
  /** Camera ids hidden with the chips. */
  hidden: string[];
  /** Only events showing any of these; empty = all. */
  what: What[];
  /** Only these colours; empty = all. */
  colours: Colour[];
  /** The event in the detail panel. */
  selected: string | null;
}

const SPAN_TOKEN = /^(\d{1,4})(m|h|d)$/;
const WALL = /^(\d{4})-(\d{2})-(\d{2})T(\d{2}):(\d{2})(?::(\d{2}))?$/;

/** "24h", "90m", "7d". */
export function spanToken(s: number): string {
  if (s % 86400 === 0) return `${s / 86400}d`;
  if (s % 3600 === 0) return `${s / 3600}h`;
  return `${Math.max(1, Math.round(s / 60))}m`;
}

export function parseSpanToken(text: string | null): number | null {
  const m = text ? SPAN_TOKEN.exec(text) : null;
  if (!m) return null;
  return Number(m[1]) * (m[2] === 'd' ? 86400 : m[2] === 'h' ? 3600 : 60);
}

/** Wall time in the hub's zone for the address bar and the inputs: "2026-11-28T18:03" (seconds only when set). */
export function wallText(t: number, timeZone: string, withSeconds = false): string {
  const p = partsInZone(t, timeZone);
  const hm = `${dateKey(p)}T${pad(p.hour)}:${pad(p.minute)}`;
  return withSeconds || p.second ? `${hm}:${pad(p.second)}` : hm;
}

/** "2026-11-28T18:03" read as wall time in the hub's zone; epoch seconds also accepted. */
export function parseWall(text: string | null, timeZone: string): number | null {
  if (!text) return null;
  if (/^\d{9,11}(\.\d+)?$/.test(text)) return Number(text);
  const m = WALL.exec(text);
  if (!m) return null;
  const [, y, mo, d, h, mi, s] = m;
  const parts: Parts = { year: +y!, month: +mo!, day: +d!, hour: +h!, minute: +mi!, second: s ? +s : 0 };
  if (parts.month < 1 || parts.month > 12 || parts.day < 1 || parts.day > 31 || parts.hour > 23 || parts.minute > 59 || parts.second > 59) return null;
  return zonedWallToEpoch(parts, timeZone);
}

function list<T extends string>(params: URLSearchParams, key: string, allowed?: readonly T[]): T[] {
  const out: T[] = [];
  for (const raw of params.getAll(key).flatMap((v) => v.split(','))) {
    const v = raw.trim() as T;
    if (v && (!allowed || allowed.includes(v)) && !out.includes(v)) out.push(v);
  }
  return out;
}

const COLOUR_IDS: readonly Colour[] = ['blue', 'green', 'yellow', 'grey'];
const WHAT_IDS: readonly What[] = WHATS.map((w) => w.id);

/**
 * The view from the address bar. `last=24h` follows now; `from` and `to` (wall time in the hub's zone) are a fixed
 * range. Nothing given: the last 24 hours, following now. Spans are kept between 5 minutes and 31 days.
 */
export function viewFromSearch(params: URLSearchParams, now: number, timeZone: string): TimelineView {
  const from = parseWall(params.get('from'), timeZone);
  const to = parseWall(params.get('to'), timeZone);
  let range: Range;
  let follow = false;
  if (from !== null && to !== null && to > from) {
    range = clampRange({ from, to });
  } else {
    const last = parseSpanToken(params.get('last'));
    range = endingAt(Math.min(MAX_SPAN_S, Math.max(MIN_SPAN_S, last ?? DEFAULT_SPAN_S)), now);
    follow = true;
  }
  return {
    range,
    follow,
    hidden: list(params, 'hide'),
    what: list(params, 'what', WHAT_IDS),
    colours: list(params, 'colour', COLOUR_IDS),
    selected: params.get('ev') || null,
  };
}

export function viewToSearch(v: TimelineView, timeZone: string): URLSearchParams {
  const p = new URLSearchParams();
  if (v.follow) {
    if (span(v.range) !== DEFAULT_SPAN_S) p.set('last', spanToken(span(v.range)));
  } else {
    p.set('from', wallText(v.range.from, timeZone));
    p.set('to', wallText(v.range.to, timeZone));
  }
  if (v.hidden.length) p.set('hide', v.hidden.join(','));
  if (v.what.length) p.set('what', v.what.join(','));
  if (v.colours.length) p.set('colour', v.colours.join(','));
  if (v.selected) p.set('ev', v.selected);
  return p;
}

// ---- colour: the one mapping --------------------------------------------------------------------------

/**
 * BLUE: a doorbell press (its own colour, Kent 2026-11-28; drawn as a marker with a bell). GREEN: an event an alert
 * rule fired for. YELLOW: the detector found a person, vehicle or animal, and no alert fired. GREY: nothing found,
 * or not analysed. Every bar, cluster, legend entry and filter uses this function and nothing else.
 */
export function eventColour(e: Pick<TimelineEvent, 'kind' | 'alert' | 'labels'>): Colour {
  if (e.kind === 'doorbell') return 'blue';
  if (e.alert) return 'green';
  if (e.labels.length > 0) return 'yellow';
  return 'grey';
}

/** A cluster takes its strongest member's colour: doorbell > alert > something seen > nothing. */
export const COLOUR_RANK: Record<Colour, number> = { grey: 0, yellow: 1, green: 2, blue: 3 };

export const COLOURS: { id: Colour; label: string; help: string }[] = [
  { id: 'blue', label: 'Doorbell press', help: 'Someone pressed the doorbell' },
  { id: 'green', label: 'Alert', help: 'An alert rule fired for it' },
  { id: 'yellow', label: 'Something seen', help: 'The detector found a person, vehicle or animal; no alert' },
  { id: 'grey', label: 'Nothing found', help: 'Movement with nothing detected, or not analysed' },
];

export function strongest(colours: Iterable<Colour>): Colour {
  let best: Colour = 'grey';
  for (const c of colours) if (COLOUR_RANK[c] > COLOUR_RANK[best]) best = c;
  return best;
}

/** What an event shows, for the filter chips. */
export function whatOf(e: Pick<TimelineEvent, 'kind' | 'labels'>): What[] {
  const out: What[] = e.labels.map((l) => l.label);
  if (e.kind === 'doorbell') out.push('doorbell');
  if (out.length === 0) out.push('nothing');
  return out;
}

export function matchesFilters(e: TimelineEvent, v: Pick<TimelineView, 'hidden' | 'what' | 'colours'>): boolean {
  if (e.camera && v.hidden.includes(e.camera)) return false;
  if (v.colours.length && !v.colours.includes(eventColour(e))) return false;
  if (v.what.length && !whatOf(e).some((w) => v.what.includes(w))) return false;
  return true;
}

/** Oldest first, then id: the order the rows and "earlier / later" use. */
export function compareStart(a: Pick<TimelineEvent, 'start' | 'id'>, b: Pick<TimelineEvent, 'start' | 'id'>): number {
  if (a.start !== b.start) return a.start - b.start;
  return a.id < b.id ? -1 : a.id > b.id ? 1 : 0;
}

// ---- words ------------------------------------------------------------------------------------------

function pad(n: number): string {
  return n < 10 ? `0${n}` : String(n);
}

const WEEKDAYS = ['Sun', 'Mon', 'Tue', 'Wed', 'Thu', 'Fri', 'Sat'];
const MONTHS = ['Jan', 'Feb', 'Mar', 'Apr', 'May', 'Jun', 'Jul', 'Aug', 'Sep', 'Oct', 'Nov', 'Dec'];

function weekday(p: Parts): string {
  return WEEKDAYS[new Date(Date.UTC(p.year, p.month - 1, p.day)).getUTCDay()]!;
}

/** "18:03:12" (or "18:03") in the zone. */
export function clockText(t: number, timeZone: string, seconds = true): string {
  const p = partsInZone(t, timeZone);
  return seconds ? `${pad(p.hour)}:${pad(p.minute)}:${pad(p.second)}` : `${pad(p.hour)}:${pad(p.minute)}`;
}

/** "Sat 28 Nov". */
export function dayText(t: number, timeZone: string): string {
  const p = partsInZone(t, timeZone);
  return `${weekday(p)} ${p.day} ${MONTHS[p.month - 1]}`;
}

/** "18:03:12" today, else "Fri 27 Nov 18:03:12". */
export function whenText(t: number, timeZone: string, now: number, seconds = true): string {
  const today = todayInZone(timeZone, now);
  const p = partsInZone(t, timeZone);
  const clock = clockText(t, timeZone, seconds);
  return dateKey(p) === today ? clock : `${dayText(t, timeZone)} ${clock}`;
}

/** "Fri 27 Nov 18:00 – Sat 28 Nov 18:00", shorter when both ends are on one day. */
export function rangeText(r: Range, timeZone: string): string {
  const e = partsInZone(r.to, timeZone);
  const midnight = e.hour === 0 && e.minute === 0 && e.second === 0;
  const endDayT = midnight ? r.to - 1 : r.to;
  const endClock = midnight ? '24:00' : clockText(r.to, timeZone, false);
  const start = `${dayText(r.from, timeZone)} ${clockText(r.from, timeZone, false)}`;
  if (dateKey(partsInZone(r.from, timeZone)) === dateKey(partsInZone(endDayT, timeZone))) return `${start} – ${endClock}`;
  return `${start} – ${dayText(endDayT, timeZone)} ${endClock}`;
}

/** "Person", "Person and vehicle", "Doorbell press", "Movement". */
export function whatText(e: Pick<TimelineEvent, 'kind' | 'labels'>): string {
  if (e.kind === 'doorbell') return 'Doorbell press';
  if (e.labels.length === 0) return 'Movement';
  const names = e.labels.map((l) => l.label);
  return capitalize(names.length === 1 ? names[0]! : `${names.slice(0, -1).join(', ')} and ${names[names.length - 1]}`);
}

export function eventLength(e: Pick<TimelineEvent, 'start' | 'end'>): number {
  return Math.max(0, e.end - e.start);
}

/** The bar's name for screen readers and its tooltip: "Person at Driveway, 18:03:12, 10 s". */
export function barLabel(e: TimelineEvent, cameraName: string, timeZone: string, now: number): string {
  const parts = [`${whatText(e)} at ${cameraName}`, whenText(e.start, timeZone, now)];
  const len = eventLength(e);
  if (len >= 1) parts.push(duration(len));
  if (e.alert) parts.push(e.title ? `alert: ${e.title}` : 'alert');
  else if (e.kind !== 'doorbell' && e.labels.length === 0) parts.push(e.analysis === 'done' ? 'nothing detected' : 'not analysed');
  return parts.join(', ');
}

export function labelsText(e: Pick<TimelineEvent, 'labels'>): string {
  return e.labels.map((l) => `${labelText(l.label)} ${Math.round(l.score * 100)}%`).join(', ');
}

// ---- the time scale and its ticks -----------------------------------------------------------------------

export interface Scale {
  range: Range;
  width: number;
  x(t: number): number;
  t(x: number): number;
}

export function makeScale(range: Range, width: number): Scale {
  const s = Math.max(1, span(range));
  const w = Math.max(1, width);
  return {
    range,
    width: w,
    x: (t) => ((t - range.from) / s) * w,
    t: (x) => range.from + (x / w) * s,
  };
}

/** Steps a tick may use, in seconds; each divides a day (or is whole days). */
export const TICK_STEPS = [60, 120, 300, 600, 900, 1800, 3600, 2 * 3600, 3 * 3600, 6 * 3600, 12 * 3600, 86400, 2 * 86400, 7 * 86400];

/** The smallest step that keeps labels at least `minPx` apart. */
export function chooseStep(spanS: number, width: number, minPx = 72): number {
  for (const step of TICK_STEPS) {
    const px = (step / Math.max(1, spanS)) * width;
    if (px >= (step >= 86400 ? Math.max(minPx, 84) : minPx)) return step;
  }
  return TICK_STEPS[TICK_STEPS.length - 1]!;
}

export interface Tick {
  t: number;
  label: string;
  /** Midnight in the hub's zone (a stronger grid line). */
  major: boolean;
}

/**
 * Ticks on wall-clock times in the hub's zone: "18:00", "18:30" ("00:00" at midnight, major); with whole-day steps
 * the day, "Sat 28". The dates themselves are on the line above (`segments`).
 */
export function makeTicks(range: Range, width: number, timeZone: string, minPx = 72): Tick[] {
  const step = chooseStep(span(range), width, minPx);
  const out: Tick[] = [];
  const firstDay = dateKey(partsInZone(range.from, timeZone));
  const lastDay = dateKey(partsInZone(range.to, timeZone));
  let day = shiftDay(firstDay, -1);
  for (let guard = 0; guard < 40 && day <= lastDay; guard++, day = shiftDay(day, 1)) {
    const [y, m, d] = day.split('-').map(Number) as [number, number, number];
    if (step >= 86400) {
      // Whole days: every day, every other day (even days since 2000-01-03) or Mondays.
      const index = Math.round((Date.UTC(y, m - 1, d) - Date.UTC(2000, 0, 3)) / 86400000);
      if (index % (step / 86400) !== 0) continue;
      const t = zonedDayStart(day, timeZone);
      if (t >= range.from && t <= range.to) out.push({ t, label: dayText(t, timeZone).replace(/ \w+$/, ''), major: true });
      continue;
    }
    for (let minute = 0; minute < 1440; minute += step / 60) {
      const t = zonedWallToEpoch({ year: y, month: m, day: d, hour: Math.floor(minute / 60), minute: minute % 60, second: 0 }, timeZone);
      if (t < range.from || t > range.to) continue;
      // A wall time skipped by a DST change does not exist: no tick for it.
      const seen = partsInZone(t, timeZone);
      if (seen.hour * 60 + seen.minute !== minute) continue;
      out.push({ t, label: `${pad(Math.floor(minute / 60))}:${pad(minute % 60)}`, major: minute === 0 });
    }
  }
  return out;
}

const MONTHS_LONG = ['January', 'February', 'March', 'April', 'May', 'June', 'July', 'August', 'September', 'October', 'November', 'December'];

export interface Segment {
  /** Where the label goes: the day's (or month's) start, or the range's start for the first one. */
  t: number;
  label: string;
}

/** The days (or, for long ranges, months) the range covers, for the date line above the ticks. */
export function segments(range: Range, timeZone: string, unit: 'day' | 'month'): Segment[] {
  const out: Segment[] = [];
  const first = partsInZone(range.from, timeZone);
  if (unit === 'month') {
    let y = first.year;
    let m = first.month;
    for (let guard = 0; guard < 3; guard++) {
      const start = zonedDayStart(`${y}-${pad(m)}-01`, timeZone);
      if (start >= range.to) break;
      out.push({ t: Math.max(start, range.from), label: `${MONTHS_LONG[m - 1]} ${y}` });
      m = m === 12 ? 1 : m + 1;
      if (m === 1) y++;
    }
    return out;
  }
  let day = dateKey(first);
  for (let guard = 0; guard < 40; guard++, day = shiftDay(day, 1)) {
    const start = zonedDayStart(day, timeZone);
    if (start >= range.to) break;
    out.push({ t: Math.max(start, range.from), label: dayText(start, timeZone) });
  }
  return out;
}

/** The timeline row of an event fetched in full (GET /events/{id}), for an event the loaded range lacks. */
export function fromHubEvent(ev: HubEvent): TimelineEvent | null {
  if (ev.kind === 'system') return null;
  const end = ev.end ? Date.parse(ev.end) / 1000 : ev.clip?.duration_s ? ev.ts + ev.clip.duration_s : ev.ts;
  const raw = ev.analysis && typeof ev.analysis === 'object' ? (ev.analysis as Record<string, unknown>) : null;
  const analysis = !raw ? 'none' : typeof raw.skipped === 'string' ? 'skipped' : raw.state === 'done' || raw.state === 'running' ? raw.state : 'none';
  const fired = (ev.notifications ?? []).find((n) => n.fired) ?? null;
  return {
    id: ev.id,
    camera: ev.camera_id,
    start: ev.ts,
    end: Math.max(ev.ts, end),
    kind: ev.kind,
    source: ev.source,
    labels: [...(ev.labels ?? [])].sort((a, b) => b.score - a.score).map((l) => ({ label: l.label, score: l.score })),
    analysis,
    alert: fired !== null,
    title: fired?.title ?? null,
    thumb: ev.thumb_url !== null,
    clip: ev.clip !== null,
  };
}

// ---- bars and clusters ------------------------------------------------------------------------------

export const MIN_BAR_PX = 3;
export const MARKER_PX = 12;

export interface BarItem {
  type: 'bar';
  key: string;
  event: TimelineEvent;
  x: number;
  w: number;
  colour: Colour;
  /** A doorbell press without a length: drawn as a marker with a bell. */
  marker: boolean;
}

export interface ClusterItem {
  type: 'cluster';
  key: string;
  events: TimelineEvent[];
  x: number;
  w: number;
  colour: Colour;
  from: number;
  to: number;
  counts: Record<Colour, number>;
}

export type RowItem = BarItem | ClusterItem;

interface Placed {
  event: TimelineEvent;
  x: number;
  w: number;
  natural: number;
  marker: boolean;
}

/**
 * A camera's events (oldest first) as things to draw. A bar runs from start to end, at least `MIN_BAR_PX` wide; a
 * doorbell press is a `MARKER_PX` marker centred on its time. Neighbours merge into one cluster (strongest colour
 * wins) when they would overlap and one of them is a marker or had to be widened to be seen, or when they overlap by
 * more than half of the shorter one. Back-to-back clips that are wide enough stay separate bars.
 */
export function layoutRow(events: TimelineEvent[], scale: Scale, camera: string, keep: string | null = null): RowItem[] {
  const placed: Placed[] = [];
  let kept: Placed | null = null;
  for (const e of events) {
    const x0 = scale.x(e.start);
    const x1 = scale.x(Math.max(e.end, e.start));
    const marker = e.kind === 'doorbell' && e.end - e.start < 1;
    const natural = marker ? 0 : x1 - x0;
    const w = marker ? MARKER_PX : Math.max(MIN_BAR_PX, natural);
    const x = marker ? x0 - MARKER_PX / 2 : x0;
    if (x + w < -MARKER_PX || x > scale.width + MARKER_PX) continue;
    // The selected event is always its own bar, drawn last (on top of any cluster around it).
    if (e.id === keep) kept = { event: e, x, w, natural, marker };
    else placed.push({ event: e, x, w, natural, marker });
  }
  const items: RowItem[] = [];
  let group: Placed[] = [];
  let gx0 = 0;
  let gx1 = 0;
  const flush = () => {
    if (group.length === 1) {
      const p = group[0]!;
      items.push({ type: 'bar', key: `${camera}|${p.event.id}`, event: p.event, x: p.x, w: p.w, colour: eventColour(p.event), marker: p.marker });
    } else if (group.length > 1) {
      const counts: Record<Colour, number> = { blue: 0, green: 0, yellow: 0, grey: 0 };
      for (const p of group) counts[eventColour(p.event)]++;
      const evs = group.map((p) => p.event);
      items.push({
        type: 'cluster',
        key: `${camera}|c|${evs[0]!.id}`,
        events: evs,
        x: gx0,
        w: gx1 - gx0,
        colour: strongest(evs.map(eventColour)),
        from: Math.min(...evs.map((e) => e.start)),
        to: Math.max(...evs.map((e) => Math.max(e.end, e.start))),
        counts,
      });
    }
    group = [];
  };
  for (const p of placed) {
    if (group.length) {
      const last = group[group.length - 1]!;
      const overlap = gx1 - p.x;
      const small = p.marker || last.marker || p.natural < MIN_BAR_PX || last.natural < MIN_BAR_PX;
      const merge = small ? overlap > -1 : overlap > Math.min(p.natural, last.natural) / 2;
      if (merge) {
        group.push(p);
        gx1 = Math.max(gx1, p.x + p.w);
        continue;
      }
      flush();
    }
    group = [p];
    gx0 = p.x;
    gx1 = p.x + p.w;
  }
  flush();
  if (kept) {
    group = [kept];
    flush();
  }
  return items;
}

/** A cluster's range to zoom into: its events with a margin, at least 5 minutes. */
export function clusterRange(c: Pick<ClusterItem, 'from' | 'to'>): Range {
  const s = Math.max(c.to - c.from, 60);
  return clampRange({ from: c.from - s * 0.15, to: c.to + s * 0.15 });
}

/** The event under `t` in a row, or the nearest one within `tolerancePx`. */
export function nearestEvent(events: TimelineEvent[], t: number, scale: Scale, tolerancePx = 10): TimelineEvent | null {
  let best: TimelineEvent | null = null;
  let bestPx = Infinity;
  const x = scale.x(t);
  for (const e of events) {
    const marker = e.kind === 'doorbell' && e.end - e.start < 1;
    const x0 = scale.x(e.start) - (marker ? MARKER_PX / 2 : 0);
    const x1 = marker ? x0 + MARKER_PX : Math.max(scale.x(e.end), x0 + MIN_BAR_PX);
    const px = x < x0 ? x0 - x : x > x1 ? x - x1 : 0;
    if (px < bestPx) {
      bestPx = px;
      best = e;
    }
  }
  return bestPx <= tolerancePx ? best : null;
}

/** The nearest event before and after `t` in a row (for "nothing here; nearest ..."). */
export function eventsAround(events: TimelineEvent[], t: number): { before: TimelineEvent | null; after: TimelineEvent | null } {
  let before: TimelineEvent | null = null;
  let after: TimelineEvent | null = null;
  for (const e of events) {
    if (e.start <= t) {
      if (!before || e.start > before.start) before = e;
    } else if (!after || e.start < after.start) {
      after = e;
    }
  }
  return { before, after };
}

/** The event before or after `current` in a list sorted with compareStart. */
export function neighbour(sorted: TimelineEvent[], current: Pick<TimelineEvent, 'start' | 'id'>, dir: -1 | 1): TimelineEvent | null {
  if (dir > 0) return sorted.find((e) => compareStart(e, current) > 0) ?? null;
  for (let i = sorted.length - 1; i >= 0; i--) if (compareStart(sorted[i]!, current) < 0) return sorted[i]!;
  return null;
}

/** The short summary of a cluster: "12 events: 2 alert or doorbell, 5 something seen, 5 nothing found". */
export function clusterText(c: Pick<ClusterItem, 'events' | 'counts'>): string {
  const parts = COLOURS.filter((k) => c.counts[k.id] > 0).map((k) => `${c.counts[k.id]} ${k.label.toLowerCase()}`);
  return `${c.events.length} events: ${parts.join(', ')}`;
}
