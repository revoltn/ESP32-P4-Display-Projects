import { describe, expect, it } from 'vitest';
import type { TimelineEvent } from '../api/types';
import { event } from '../test/fixtures';
import {
  activePreset,
  barLabel,
  centreOn,
  chooseStep,
  clampRange,
  clusterRange,
  clusterText,
  compareStart,
  eventColour,
  eventsAround,
  fetchWindow,
  fromHubEvent,
  layoutRow,
  segments,
  makeScale,
  makeTicks,
  matchesFilters,
  MAX_SPAN_S,
  MIN_SPAN_S,
  nearestEvent,
  neighbour,
  panRange,
  parseSpanToken,
  parseWall,
  presetRange,
  rangeText,
  spanToken,
  stepRange,
  strongest,
  viewFromSearch,
  viewToSearch,
  wallText,
  whatOf,
  whenText,
  zoomRange,
  type BarItem,
  type ClusterItem,
} from './timeline';

const BNE = 'Australia/Brisbane';
const at = (iso: string) => Date.parse(iso) / 1000;
// Sat 28 Nov 2026 18:00 in Brisbane (UTC+10, no DST).
const NOW = at('2026-11-28T08:00:00Z');

let seq = 0;
function ev(start: number, end: number = start + 10, more: Partial<TimelineEvent> = {}): TimelineEvent {
  seq++;
  return {
    id: `e${String(seq).padStart(4, '0')}`,
    camera: 'front',
    start,
    end,
    kind: 'motion',
    source: 'clip',
    labels: [],
    analysis: 'done',
    alert: false,
    title: null,
    thumb: true,
    clip: true,
    ...more,
  };
}

describe('range maths', () => {
  it('keeps spans between 5 minutes and 31 days around the middle', () => {
    expect(clampRange({ from: 1000, to: 1060 })).toEqual({ from: 1030 - 150, to: 1030 + 150 });
    const wide = clampRange({ from: 0, to: 40 * 86400 });
    expect(wide.to - wide.from).toBe(MAX_SPAN_S);
    expect((wide.from + wide.to) / 2).toBe(20 * 86400);
    expect(clampRange({ from: 5000, to: 2000 })).toEqual({ from: 2000, to: 5000 });
  });

  it('zooms around the anchor and stops at the limits', () => {
    const r = { from: 0, to: 3600 };
    expect(zoomRange(r, 0.5, 900)).toEqual({ from: 450, to: 2250 }); // the anchor stays a quarter in
    expect(zoomRange(r, 0.5)).toEqual({ from: 900, to: 2700 });
    expect(zoomRange(r, 0.001, 0).to - zoomRange(r, 0.001, 0).from).toBe(MIN_SPAN_S);
    const out = zoomRange({ from: 0, to: 20 * 86400 }, 4);
    expect(out.to - out.from).toBe(MAX_SPAN_S);
  });

  it('pans, steps and centres', () => {
    expect(panRange({ from: 0, to: 600 }, 60)).toEqual({ from: 60, to: 660 });
    expect(stepRange({ from: 600, to: 1200 }, -1)).toEqual({ from: 0, to: 600 });
    expect(stepRange({ from: 600, to: 1200 }, 1)).toEqual({ from: 1200, to: 1800 });
    expect(centreOn({ from: 0, to: 600 }, 5000)).toEqual({ from: 4700, to: 5300 });
  });

  it('asks the hub for a quarter more each side, never over 31 days', () => {
    expect(fetchWindow({ from: 4000, to: 8000 })).toEqual({ from: 3000, to: 9000 });
    const w = fetchWindow({ from: 0, to: 30 * 86400 });
    expect(w.to - w.from).toBe(MAX_SPAN_S);
  });

  it('presets: the last hours follow now; today and yesterday are calendar days in the hub zone', () => {
    expect(presetRange('6h', NOW, BNE)).toEqual({ range: { from: NOW - 6 * 3600, to: NOW }, follow: true });
    expect(presetRange('today', NOW, BNE)).toEqual({ range: { from: at('2026-11-27T14:00:00Z'), to: at('2026-11-28T14:00:00Z') }, follow: false });
    expect(presetRange('yesterday', NOW, BNE).range).toEqual({ from: at('2026-11-26T14:00:00Z'), to: at('2026-11-27T14:00:00Z') });
    expect(activePreset({ from: NOW - 86400, to: NOW }, true, NOW, BNE)).toBe('24h');
    expect(activePreset({ from: NOW - 86400, to: NOW }, false, NOW, BNE)).toBeNull();
    expect(activePreset(presetRange('yesterday', NOW, BNE).range, false, NOW, BNE)).toBe('yesterday');
  });
});

describe('the address bar', () => {
  it('defaults to the last 24 hours following now', () => {
    const v = viewFromSearch(new URLSearchParams(''), NOW, BNE);
    expect(v).toEqual({ range: { from: NOW - 86400, to: NOW }, follow: true, hidden: [], what: [], colours: [], selected: null });
    expect(viewToSearch(v, BNE).toString()).toBe('');
  });

  it('round-trips a fixed range in wall time of the hub zone, filters and the selected event', () => {
    const v = viewFromSearch(new URLSearchParams('from=2026-11-28T06:30&to=2026-11-28T09:15:30&hide=side,back_yard&what=person,doorbell,ghost&colour=green&ev=ev_1'), NOW, BNE);
    expect(v.range).toEqual({ from: at('2026-11-27T20:30:00Z'), to: at('2026-11-27T23:15:30Z') });
    expect(v.follow).toBe(false);
    expect(v.hidden).toEqual(['side', 'back_yard']);
    expect(v.what).toEqual(['person', 'doorbell']);
    expect(v.colours).toEqual(['green']);
    expect(v.selected).toBe('ev_1');
    const back = viewToSearch(v, BNE);
    expect(back.get('from')).toBe('2026-11-28T06:30');
    expect(back.get('to')).toBe('2026-11-28T09:15:30');
    expect(viewFromSearch(back, NOW, BNE)).toEqual(v);
  });

  it('keeps a following span as last=...; clamps nonsense', () => {
    const v = viewFromSearch(new URLSearchParams('last=6h'), NOW, BNE);
    expect(v.range).toEqual({ from: NOW - 6 * 3600, to: NOW });
    expect(viewToSearch(v, BNE).toString()).toBe('last=6h');
    expect(viewFromSearch(new URLSearchParams('last=1m'), NOW, BNE).range.from).toBe(NOW - MIN_SPAN_S);
    expect(viewFromSearch(new URLSearchParams('last=90d'), NOW, BNE).range.from).toBe(NOW - MAX_SPAN_S);
    // A broken fixed range falls back to the default.
    expect(viewFromSearch(new URLSearchParams('from=2026-13-01T00:00&to=x'), NOW, BNE).follow).toBe(true);
    const tiny = viewFromSearch(new URLSearchParams('from=2026-11-28T06:30&to=2026-11-28T06:31'), NOW, BNE).range;
    expect(tiny.to - tiny.from).toBe(MIN_SPAN_S);
  });

  it('span tokens and wall text', () => {
    expect([spanToken(86400), spanToken(7 * 86400), spanToken(5400), spanToken(7200)]).toEqual(['1d', '7d', '90m', '2h']);
    expect(parseSpanToken('3d')).toBe(3 * 86400);
    expect(parseSpanToken('3w')).toBeNull();
    expect(wallText(at('2026-11-27T23:15:30Z'), BNE)).toBe('2026-11-28T09:15:30');
    expect(wallText(at('2026-11-27T23:15:00Z'), BNE)).toBe('2026-11-28T09:15');
    expect(parseWall('1795000000', BNE)).toBe(1795000000);
    expect(parseWall('2026-11-28T25:00', BNE)).toBeNull();
  });
});

describe('colour mapping', () => {
  it('blue for a doorbell press, green for a fired alert, yellow for something seen, grey for nothing', () => {
    expect(eventColour(ev(0, 0, { kind: 'doorbell', source: 'push' }))).toBe('blue');
    expect(eventColour(ev(0, 0, { kind: 'doorbell', alert: true }))).toBe('blue');
    expect(eventColour(ev(0, 10, { alert: true }))).toBe('green');
    expect(eventColour(ev(0, 10, { alert: true, labels: [{ label: 'person', score: 0.9 }] }))).toBe('green');
    expect(eventColour(ev(0, 10, { labels: [{ label: 'vehicle', score: 0.6 }] }))).toBe('yellow');
    expect(eventColour(ev(0, 10))).toBe('grey');
    expect(eventColour(ev(0, 10, { analysis: 'none' }))).toBe('grey');
    expect(strongest(['grey', 'yellow', 'grey'])).toBe('yellow');
    expect(strongest(['yellow', 'green'])).toBe('green');
    expect(strongest([])).toBe('grey');
    expect(strongest(['green', 'blue', 'yellow'])).toBe('blue');
  });

  it('filters by camera, colour and what was seen', () => {
    const person = ev(0, 10, { labels: [{ label: 'person', score: 0.9 }] });
    const press = ev(0, 0, { kind: 'doorbell', camera: 'door' });
    const nothing = ev(0, 10);
    expect(whatOf(person)).toEqual(['person']);
    expect(whatOf(press)).toEqual(['doorbell']);
    expect(whatOf(nothing)).toEqual(['nothing']);
    const none = { hidden: [], what: [], colours: [] };
    expect([person, press, nothing].every((e) => matchesFilters(e, none))).toBe(true);
    expect(matchesFilters(press, { ...none, hidden: ['door'] })).toBe(false);
    expect([person, press, nothing].filter((e) => matchesFilters(e, { ...none, colours: ['blue', 'grey'] }))).toEqual([press, nothing]);
    expect([person, press, nothing].filter((e) => matchesFilters(e, { ...none, colours: ['green'] }))).toEqual([]);
    expect([person, press, nothing].filter((e) => matchesFilters(e, { ...none, what: ['person', 'nothing'] }))).toEqual([person, nothing]);
  });
});

describe('words', () => {
  it('names a bar the way a person would say it', () => {
    const today = ev(at('2026-11-28T08:03:12Z'), at('2026-11-28T08:03:22Z'), { labels: [{ label: 'person', score: 0.9 }] });
    expect(barLabel(today, 'Driveway', BNE, NOW)).toBe('Person at Driveway, 18:03:12, 10 s');
    const yesterday = ev(at('2026-11-27T08:03:12Z'), at('2026-11-27T08:03:42Z'), { alert: true, title: 'Person at Driveway', labels: [{ label: 'person', score: 0.9 }, { label: 'animal', score: 0.4 }] });
    expect(barLabel(yesterday, 'Driveway', BNE, NOW)).toBe('Person and animal at Driveway, Fri 27 Nov 18:03:12, 30 s, alert: Person at Driveway');
    const press = ev(at('2026-11-28T07:00:00Z'), at('2026-11-28T07:00:00Z'), { kind: 'doorbell', source: 'push', clip: false });
    expect(barLabel(press, 'Doorbell', BNE, NOW)).toBe('Doorbell press at Doorbell, 17:00:00');
    expect(barLabel(ev(NOW - 60, NOW - 50, { analysis: 'skipped' }), 'Side', BNE, NOW)).toBe('Movement at Side, 17:59:00, 10 s, not analysed');
    expect(barLabel(ev(NOW - 60, NOW - 50), 'Side', BNE, NOW)).toContain('nothing detected');
  });

  it('times and ranges in the hub zone', () => {
    expect(whenText(NOW, BNE, NOW)).toBe('18:00:00');
    expect(whenText(NOW - 86400, BNE, NOW, false)).toBe('Fri 27 Nov 18:00');
    expect(rangeText({ from: NOW - 86400, to: NOW }, BNE)).toBe('Fri 27 Nov 18:00 – Sat 28 Nov 18:00');
    expect(rangeText(presetRange('today', NOW, BNE).range, BNE)).toBe('Sat 28 Nov 00:00 – 24:00');
    expect(rangeText({ from: NOW - 3600, to: NOW }, BNE)).toBe('Sat 28 Nov 17:00 – 18:00');
  });
});

describe('scale and ticks', () => {
  it('maps time to pixels and back', () => {
    const s = makeScale({ from: 1000, to: 2000 }, 500);
    expect(s.x(1500)).toBe(250);
    expect(s.t(100)).toBe(1200);
  });

  it('chooses a step that keeps labels apart', () => {
    expect(chooseStep(86400, 1000)).toBe(2 * 3600); // 12 labels at 83 px
    expect(chooseStep(3600, 1000)).toBe(300);
    expect(chooseStep(7 * 86400, 1000)).toBe(86400);
    expect(chooseStep(31 * 86400, 1000)).toBe(7 * 86400);
    expect(chooseStep(86400, 300)).toBe(6 * 3600); // a phone
  });

  it('puts ticks on wall-clock hours in the hub zone; midnight is major; the dates go on the line above', () => {
    const r = { from: at('2026-11-27T08:00:00Z'), to: NOW };
    const ticks = makeTicks(r, 1000, BNE);
    expect(ticks[0]).toEqual({ t: at('2026-11-27T08:00:00Z'), label: '18:00', major: false });
    expect(ticks.find((t) => t.major)).toEqual({ t: at('2026-11-27T14:00:00Z'), label: '00:00', major: true });
    expect(ticks.map((t) => t.label)).toContain('06:00');
    expect(ticks).toHaveLength(13);
    expect(segments(r, BNE, 'day')).toEqual([
      { t: r.from, label: 'Fri 27 Nov' },
      { t: at('2026-11-27T14:00:00Z'), label: 'Sat 28 Nov' },
    ]);
    // Seven days: one tick a day at midnight, the month above.
    const week = { from: NOW - 7 * 86400, to: NOW };
    const days = makeTicks(week, 1000, BNE);
    expect(days.every((t) => t.major)).toBe(true);
    expect(days.map((t) => t.label)).toEqual(['Sun 22', 'Mon 23', 'Tue 24', 'Wed 25', 'Thu 26', 'Fri 27', 'Sat 28']);
    expect(segments(week, BNE, 'month')).toEqual([{ t: week.from, label: 'November 2026' }]);
    expect(segments({ from: at('2026-11-25T00:00:00Z'), to: at('2026-12-05T00:00:00Z') }, BNE, 'month').map((s) => s.label)).toEqual(['November 2026', 'December 2026']);
  });

  it('follows a DST change in a zone that has one', () => {
    // Sydney moved from +10 to +11 at 02:00 on 4 Oct 2026: hourly ticks stay on the wall-clock hour.
    const r = { from: at('2026-10-03T14:00:00Z'), to: at('2026-10-03T20:00:00Z') };
    const labels = makeTicks(r, 600, 'Australia/Sydney', 40).map((t) => t.label);
    expect(labels).toContain('03:00');
    expect(labels).not.toContain('02:00');
  });
});

describe('bars and clusters', () => {
  const day = { from: NOW - 86400, to: NOW };

  it('draws each event from start to end, at least 3 px; a press is a marker', () => {
    const scale = makeScale({ from: 0, to: 1000 }, 1000);
    const items = layoutRow([ev(100, 150), ev(300, 300.5), ev(600, 600, { kind: 'doorbell', source: 'push' })], scale, 'front');
    expect(items.map((i) => i.type)).toEqual(['bar', 'bar', 'bar']);
    const [a, b, c] = items as BarItem[];
    expect([a!.x, a!.w, a!.marker]).toEqual([100, 50, false]);
    expect(b!.w).toBe(3);
    expect([c!.x, c!.w, c!.marker, c!.colour]).toEqual([594, 12, true, 'blue']);
  });

  it('keeps back-to-back clips apart when they are wide enough', () => {
    const scale = makeScale({ from: 0, to: 600 }, 1200);
    const items = layoutRow([ev(100, 130), ev(130, 160), ev(161, 190)], scale, 'front');
    expect(items.every((i) => i.type === 'bar')).toBe(true);
  });

  it('merges what would overlap far out; the strongest colour wins and the counts add up', () => {
    const scale = makeScale(day, 800); // 108 s a pixel
    const events = [
      ev(NOW - 50000, NOW - 49990),
      ev(NOW - 49950, NOW - 49940, { labels: [{ label: 'person', score: 0.8 }] }),
      ev(NOW - 49900, NOW - 49890, { alert: true }),
      ev(NOW - 10000, NOW - 9990),
    ];
    const items = layoutRow(events, scale, 'front');
    expect(items).toHaveLength(2);
    const c = items[0] as ClusterItem;
    expect(c.type).toBe('cluster');
    expect(c.events).toHaveLength(3);
    expect(c.colour).toBe('green');
    expect(c.counts).toEqual({ blue: 0, green: 1, yellow: 1, grey: 1 });
    expect([c.from, c.to]).toEqual([NOW - 50000, NOW - 49890]);
    expect(clusterText(c)).toBe('3 events: 1 alert, 1 something seen, 1 nothing found');
    // A press in a cluster makes it blue: doorbell > alert > something seen > nothing.
    const withPress = layoutRow([...events.slice(0, 3), ev(NOW - 49920, NOW - 49920, { kind: 'doorbell', source: 'push' })].sort(compareStart), scale, 'front')[0] as ClusterItem;
    expect(withPress.colour).toBe('blue');
    expect(withPress.counts.blue).toBe(1);
    expect(items[1]!.type).toBe('bar');
    const z = clusterRange(c);
    expect(z.to - z.from).toBe(MIN_SPAN_S);
    expect(z.from).toBeLessThan(c.from);
    expect(z.to).toBeGreaterThan(c.to);
  });

  it('keeps the selected event out of any cluster, drawn last', () => {
    const scale = makeScale(day, 800);
    const events = [ev(NOW - 50000), ev(NOW - 49950), ev(NOW - 49900)];
    const items = layoutRow(events, scale, 'front', events[1]!.id);
    expect(items.map((i) => i.type)).toEqual(['cluster', 'bar']);
    expect((items[0] as ClusterItem).events).toHaveLength(2);
    expect((items[1] as BarItem).event).toBe(events[1]);
  });

  it('stays bounded with 2,000 events in a day', () => {
    const events = Array.from({ length: 2000 }, (_, i) => ev(NOW - 86400 + i * 43, NOW - 86400 + i * 43 + 15));
    const items = layoutRow(events, makeScale(day, 1000), 'front');
    expect(items.length).toBeLessThan(400);
    const total = items.reduce((n, i) => n + (i.type === 'cluster' ? i.events.length : 1), 0);
    expect(total).toBe(2000);
  });

  it('finds the event under a click, or the nearest within the tolerance', () => {
    const scale = makeScale({ from: 0, to: 1000 }, 1000);
    const a = ev(100, 150);
    const b = ev(400, 410);
    expect(nearestEvent([a, b], 120, scale)).toBe(a);
    expect(nearestEvent([a, b], 158, scale)).toBe(a);
    expect(nearestEvent([a, b], 250, scale)).toBeNull();
    expect(eventsAround([a, b], 250)).toEqual({ before: a, after: b });
  });

  it('turns a full event into its timeline row', () => {
    const full = event({
      id: 'ev9',
      ts: 1000,
      end: new Date(1012 * 1000).toISOString(),
      labels: [{ label: 'vehicle', score: 0.5, frames: 2 }, { label: 'person', score: 0.9, frames: 3 }],
      analysis: { state: 'done' },
      notifications: [
        { rule: 'a', fired: false, reason: 'cooldown', title: 'Held', label: null, at: 1, deliveries: [] },
        { rule: 'b', fired: true, reason: null, title: 'Person at Front', label: 'person', at: 1, deliveries: [] },
      ],
    });
    expect(fromHubEvent(full)).toEqual({
      id: 'ev9', camera: 'front', start: 1000, end: 1012, kind: 'motion', source: 'clip',
      labels: [{ label: 'person', score: 0.9 }, { label: 'vehicle', score: 0.5 }],
      analysis: 'done', alert: true, title: 'Person at Front', thumb: false, clip: true,
    });
    expect(fromHubEvent(event({ kind: 'system' }))).toBeNull();
    expect(fromHubEvent(event({ analysis: { skipped: 'no_model' }, clip: null }))!.analysis).toBe('skipped');
  });

  it('earlier and later in start order, ties by id', () => {
    const a = ev(100);
    const b = ev(200);
    const c = ev(200);
    const sorted = [c, a, b].sort(compareStart);
    expect(sorted).toEqual([a, b, c]);
    expect(neighbour(sorted, b, 1)).toBe(c);
    expect(neighbour(sorted, b, -1)).toBe(a);
    expect(neighbour(sorted, a, -1)).toBeNull();
  });
});
