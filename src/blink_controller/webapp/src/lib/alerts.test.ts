import { describe, expect, it } from 'vitest';
import {
  ALERT_HL_MAX_AGE_S,
  DEFAULT_HL,
  EMPTY_HIGHLIGHTS,
  MAX_TOASTS,
  deliveryText,
  highlightReducer,
  holdReasonText,
  looksSignedOut,
  notificationSummary,
  parseAnalysis,
  pillText,
  shortAge,
  skippedText,
  toastFromMessage,
  toastHeadline,
  toastReducer,
  type AlertLike,
  type CameraHl,
  type EventLike,
  type HighlightState,
  type Toast,
} from './alerts';

const NOW = 1_795_000_000_000;
const HL = DEFAULT_HL;

function alert(over: Partial<AlertLike> = {}): AlertLike {
  return { t: 'alert', camera: 'front', kind: 'motion', ts: NOW / 1000, event: 'ev1', label: 'person', title: 'Person at Front', still: 'st1', etag: 'e', rule: 'r', ...over };
}

describe('toasts', () => {
  it('are made from an alert with everything the hub sent', () => {
    const t = toastFromMessage(alert(), NOW);
    expect(t).toMatchObject({ id: 'ev:ev1', kind: 'motion', camera: 'front', event: 'ev1', title: 'Person at Front', label: 'person', still: 'st1', at: NOW });
  });

  it('are made from a bare doorbell message', () => {
    const t = toastFromMessage({ t: 'doorbell', camera: 'door', ts: 5 }, NOW);
    expect(t).toMatchObject({ id: 'doorbell:door:5', kind: 'doorbell', event: null, title: null });
    expect(toastHeadline(t, 'Front door')).toBe('Doorbell at Front door');
  });

  it('say what they can without a title', () => {
    const t = toastFromMessage(alert({ title: null }), NOW);
    expect(toastHeadline(t, 'Front')).toBe('Person at Front');
    expect(toastHeadline({ ...t, label: null }, 'Front')).toBe('Movement at Front');
  });

  it('stack newest first, at most four, and one per event', () => {
    let list: Toast[] = [];
    for (let i = 0; i < 6; i++) list = toastReducer(list, { type: 'push', toast: toastFromMessage(alert({ event: `e${i}` }), NOW + i) });
    expect(list.map((t) => t.event)).toEqual(['e5', 'e4', 'e3', 'e2']);
    expect(list).toHaveLength(MAX_TOASTS);
    list = toastReducer(list, { type: 'push', toast: toastFromMessage(alert({ event: 'e3', title: 'again' }), NOW + 9) });
    expect(list.map((t) => t.event)).toEqual(['e3', 'e5', 'e4', 'e2']);
    expect(list[0]!.title).toBe('again');
    expect(toastReducer(list, { type: 'dismiss', id: 'ev:e3' }).map((t) => t.event)).toEqual(['e5', 'e4', 'e2']);
    expect(toastReducer(list, { type: 'clear' })).toEqual([]);
  });

  it('merge a doorbell alert into the bare doorbell message of the same press', () => {
    let list = toastReducer([], { type: 'push', toast: toastFromMessage({ t: 'doorbell', camera: 'door', ts: 5 }, NOW) });
    list = toastReducer(list, { type: 'push', toast: toastFromMessage(alert({ camera: 'door', kind: 'doorbell', event: 'evd' }), NOW + 4000) });
    expect(list).toHaveLength(1);
    expect(list[0]).toMatchObject({ event: 'evd', kind: 'doorbell' });
    // Another camera is its own toast.
    list = toastReducer(list, { type: 'push', toast: toastFromMessage({ t: 'doorbell', camera: 'other', ts: 6 }, NOW + 5000) });
    expect(list).toHaveLength(2);
  });
});

describe('the tile highlight', () => {
  const run = (s: HighlightState, a: Parameters<typeof highlightReducer>[1]) => highlightReducer(s, a);
  const clipEvent = (over: Partial<EventLike> = {}): EventLike => ({ camera: 'front', kind: 'motion', event: 'evc', ts: NOW / 1000 - 20, src: 'clip', fresh: true, ...over });
  const motion = (s: HighlightState, now = NOW, hl: CameraHl = HL, camera = 'front') => run(s, { type: 'motion', camera, ts: now / 1000, now, hl });
  const press = (s: HighlightState, now = NOW, hl: CameraHl = HL) => run(s, { type: 'doorbell', msg: { t: 'doorbell', camera: 'front', ts: now / 1000 }, now, hl });
  const clip = (s: HighlightState, now = NOW, hl: CameraHl = HL, ev: EventLike = clipEvent()) => run(s, { type: 'clip', msg: ev, now, hl });

  it('a doorbell press is a green-bell highlight for bell_s, 30 s by default', () => {
    const a = run(EMPTY_HIGHLIGHTS, { type: 'doorbell', msg: { t: 'doorbell', camera: 'door', ts: NOW / 1000 }, now: NOW, hl: HL });
    expect(a.active.door).toMatchObject({ kind: 'doorbell', from: NOW, until: NOW + 30_000, event: null, label: null, title: null });
    const b = run(EMPTY_HIGHLIGHTS, { type: 'alert', msg: alert({ camera: 'door', kind: 'doorbell' }), now: NOW, hl: HL });
    expect(b.active.door).toMatchObject({ kind: 'doorbell', until: NOW + 30_000 });
  });

  it('immediate movement is a motion highlight for mov_s, 30 s by default', () => {
    expect(motion(EMPTY_HIGHLIGHTS).active.front).toMatchObject({ kind: 'motion', until: NOW + 30_000, event: null, label: null });
  });

  it('a fresh clip from the queue is a clip highlight for clip_s', () => {
    expect(clip(EMPTY_HIGHLIGHTS).active.front).toMatchObject({ kind: 'clip', until: NOW + 30_000, event: 'evc' });
  });

  it('only a fresh motion clip counts: not a backlog clip, a press from push, a doorbell clip or a system event', () => {
    for (const bad of [
      clipEvent({ fresh: false }),
      clipEvent({ fresh: null }),
      clipEvent({ fresh: undefined }),
      clipEvent({ src: 'push' }),
      clipEvent({ src: null }),
      clipEvent({ kind: 'doorbell' }),
      clipEvent({ kind: 'system' }),
      clipEvent({ camera: null }),
    ]) {
      expect(clip(EMPTY_HIGHLIGHTS, NOW, HL, bad), JSON.stringify(bad)).toBe(EMPTY_HIGHLIGHTS);
    }
  });

  it('a highlight whose seconds are 0 (switched off for that camera) is never drawn', () => {
    const off: CameraHl = { bell_s: 0, mov_s: 0, clip_s: 0 };
    expect(press(EMPTY_HIGHLIGHTS, NOW, off)).toBe(EMPTY_HIGHLIGHTS);
    expect(motion(EMPTY_HIGHLIGHTS, NOW, off)).toBe(EMPTY_HIGHLIGHTS);
    expect(clip(EMPTY_HIGHLIGHTS, NOW, off)).toBe(EMPTY_HIGHLIGHTS);
    expect(run(EMPTY_HIGHLIGHTS, { type: 'alert', msg: alert(), now: NOW, hl: off })).toBe(EMPTY_HIGHLIGHTS);
    // each kind on its own seconds
    const mixed: CameraHl = { bell_s: 90, mov_s: 0, clip_s: 7 };
    expect(press(EMPTY_HIGHLIGHTS, NOW, mixed).active.front!.until).toBe(NOW + 90_000);
    expect(motion(EMPTY_HIGHLIGHTS, NOW, mixed)).toBe(EMPTY_HIGHLIGHTS);
    expect(clip(EMPTY_HIGHLIGHTS, NOW, mixed).active.front!.until).toBe(NOW + 7000);
  });

  it('priority: doorbell > motion > clip; a weaker one never replaces an active stronger one', () => {
    const bell = press(EMPTY_HIGHLIGHTS);
    expect(motion(bell, NOW + 5000)).toBe(bell);
    expect(clip(bell, NOW + 5000)).toBe(bell);
    const mov = motion(EMPTY_HIGHLIGHTS);
    expect(clip(mov, NOW + 5000)).toBe(mov);
    expect(run(mov, { type: 'alert', msg: alert({ ts: NOW / 1000 + 5 }), now: NOW + 5000, hl: HL })).toBe(mov); // a rule alert is clip strength
    expect(press(mov, NOW + 5000).active.front).toMatchObject({ kind: 'doorbell', until: NOW + 35_000 });
    expect(motion(clip(EMPTY_HIGHLIGHTS), NOW + 5000).active.front).toMatchObject({ kind: 'motion', until: NOW + 35_000 });
  });

  it('a weaker highlight is accepted again once the stronger one has ended', () => {
    const bell = press(EMPTY_HIGHLIGHTS);
    expect(clip(bell, NOW + 30_000).active.front).toMatchObject({ kind: 'clip', until: NOW + 60_000 });
  });

  it('the same or a stronger one restarts the clock (repeated movement extends it)', () => {
    let s = motion(EMPTY_HIGHLIGHTS);
    s = motion(s, NOW + 20_000);
    expect(s.active.front).toMatchObject({ from: NOW + 20_000, until: NOW + 50_000 });
    let c = clip(EMPTY_HIGHLIGHTS);
    c = run(c, { type: 'alert', msg: alert({ event: 'ev2', label: 'vehicle', title: 'Vehicle at Front', ts: NOW / 1000 + 25 }), now: NOW + 25_000, hl: HL });
    expect(c.active.front).toMatchObject({ kind: 'clip', from: NOW + 25_000, until: NOW + 55_000, label: 'vehicle', event: 'ev2' });
  });

  it('a rule alert with a label upgrades a clip highlight; a stale alert marks nothing', () => {
    const old = alert({ ts: NOW / 1000 - ALERT_HL_MAX_AGE_S - 1 });
    expect(run(EMPTY_HIGHLIGHTS, { type: 'alert', msg: old, now: NOW, hl: HL })).toBe(EMPTY_HIGHLIGHTS);
    const edge = alert({ ts: NOW / 1000 - ALERT_HL_MAX_AGE_S });
    expect(run(EMPTY_HIGHLIGHTS, { type: 'alert', msg: edge, now: NOW, hl: HL }).active.front).toMatchObject({ kind: 'clip' });
  });

  it('expires', () => {
    const s = motion(EMPTY_HIGHLIGHTS);
    expect(run(s, { type: 'expire', now: NOW + 29_999 })).toBe(s);
    expect(run(s, { type: 'expire', now: NOW + 30_000 }).active).toEqual({});
  });

  it('is per camera', () => {
    const s = motion(press(EMPTY_HIGHLIGHTS), NOW, HL, 'back');
    expect(Object.keys(s.active).sort()).toEqual(['back', 'front']);
  });

  it('a tap clears it, and the same event or an older one does not bring it back', () => {
    let s = clip(EMPTY_HIGHLIGHTS);
    s = run(s, { type: 'clear', camera: 'front' });
    expect(s.active).toEqual({});
    expect(run(s, { type: 'alert', msg: alert({ event: 'evc', ts: NOW / 1000 }), now: NOW + 1000, hl: HL }).active).toEqual({});
    expect(run(s, { type: 'alert', msg: alert({ event: 'ev2', ts: NOW / 1000 + 30 }), now: NOW + 30_000, hl: HL }).active.front).toBeDefined();
  });

  it('clearing a bare press or movement ignores that one only', () => {
    let s = run(EMPTY_HIGHLIGHTS, { type: 'doorbell', msg: { t: 'doorbell', camera: 'door', ts: 100 }, now: NOW, hl: HL });
    s = run(s, { type: 'clear', camera: 'door' });
    expect(run(s, { type: 'doorbell', msg: { t: 'doorbell', camera: 'door', ts: 100 }, now: NOW + 1, hl: HL }).active).toEqual({});
    expect(run(s, { type: 'doorbell', msg: { t: 'doorbell', camera: 'door', ts: 160 }, now: NOW + 60_000, hl: HL }).active.door).toBeDefined();
    let m = run(EMPTY_HIGHLIGHTS, { type: 'motion', camera: 'front', ts: 100, now: NOW, hl: HL });
    m = run(m, { type: 'clear', camera: 'front' });
    expect(run(m, { type: 'motion', camera: 'front', ts: 100, now: NOW + 1, hl: HL }).active).toEqual({});
    expect(run(m, { type: 'motion', camera: 'front', ts: 105, now: NOW + 5000, hl: HL }).active.front).toBeDefined();
  });
});

describe('the pill', () => {
  it('says the label, else the title, else the kind of highlight', () => {
    expect(pillText({ kind: 'clip', label: 'person', title: 'Person at Front' })).toBe('Person');
    expect(pillText({ kind: 'clip', label: null, title: 'Motion at Front' })).toBe('Motion at Front');
    expect(pillText({ kind: 'clip', label: null, title: null })).toBe('Clip · Movement');
    expect(pillText({ kind: 'motion', label: null, title: null })).toBe('Movement');
    expect(pillText({ kind: 'doorbell', label: 'person', title: 'x' })).toBeNull(); // the bell says it
    // The tile names its camera already.
    expect(pillText({ kind: 'clip', label: null, title: 'Movement at Front door' }, 'Front door')).toBe('Movement');
    expect(pillText({ kind: 'clip', label: null, title: 'Gate opened' }, 'Front door')).toBe('Gate opened');
    expect(pillText({ kind: 'clip', label: null, title: ' at Front door' }, 'Front door')).toBe(' at Front door');
  });
  it('has a short age', () => {
    expect([0, 9, 10, 59, 60, 125, 3599, 3600, 7300, 90000].map(shortAge)).toEqual(['now', 'now', '10s', '59s', '1m', '2m', '59m', '1h', '2h', '1d']);
  });
});

describe('the detector record', () => {
  const done = {
    v: 1,
    state: 'done',
    partial: false,
    labels: { person: { score: 0.9, frames: 3 } },
    hits: [
      { f: 2, k: 'person', l: 'person', s: 0.9, b: [0.1, 0.2, 0.3, 0.5] },
      { f: 2, k: 'vehicle', l: 'car', s: 0.7, b: [0.6, 0.5, 0.3, 0.3] },
      { f: 4, k: 'person', l: 'person', s: 0.5, b: [0.7, 0.2, 0.1, 0.4] },
    ],
    best: { f: 2, t: 1.5, k: 'person', s: 0.9, b: [0.1, 0.2, 0.3, 0.5] },
    frames: [],
  };

  it('keeps the boxes of the best frame, as fractions', () => {
    const a = parseAnalysis(done);
    expect(a.state).toBe('done');
    expect(a.boxes).toEqual([
      { kind: 'person', label: 'person', score: 0.9, box: [0.1, 0.2, 0.3, 0.5] },
      { kind: 'vehicle', label: 'car', score: 0.7, box: [0.6, 0.5, 0.3, 0.3] },
    ]);
    expect(a.bestKind).toBe('person');
  });
  it('falls back to the best box alone', () => {
    expect(parseAnalysis({ ...done, hits: [] }).boxes).toHaveLength(1);
  });
  it('reads the other states', () => {
    expect(parseAnalysis(null).state).toBe('none');
    expect(parseAnalysis({ state: 'running' }).state).toBe('running');
    const s = parseAnalysis({ skipped: 'no_model' });
    expect(s).toMatchObject({ state: 'skipped', skipped: 'no_model' });
    expect(skippedText(s.skipped)).toMatch(/model is not installed/);
    expect(parseAnalysis({ ...done, partial: true }).partial).toBe(true);
    expect(parseAnalysis({ state: 'done', best: null, hits: 'bad' }).boxes).toEqual([]);
  });
});

describe('why an alert was held back, in words', () => {
  it('names each reason the hub stores', () => {
    expect(holdReasonText('backlog')).toMatch(/older than the age limit \(10 minutes/);
    expect(holdReasonText('snoozed')).toBe('snoozed');
    expect(holdReasonText('cooldown')).toMatch(/^cooldown/);
    expect(holdReasonText('cooldown_global')).toMatch(/another camera/);
    expect(holdReasonText('rate_limit')).toMatch(/too many/);
    expect(holdReasonText('something_new')).toBe('something new');
    expect(notificationSummary({ rule: 'r', fired: true, reason: null, title: 't', label: null, at: 1, deliveries: [] })).toBe('Announced');
    expect(notificationSummary({ rule: 'r', fired: false, reason: 'cooldown', title: 't', label: null, at: 1, deliveries: [] })).toMatch(/^Held back: cooldown/);
  });
  it('words each delivery', () => {
    expect(deliveryText({ target: 'phone', state: 'sent' })).toBe('phone: sent');
    expect(deliveryText({ target: 'phone', state: 'failed', error: 'timeout' })).toBe('phone: failed (timeout)');
    expect(deliveryText({ target: 'phone', state: 'retry' })).toBe('phone: trying again');
    expect(deliveryText({ target: 'phone', state: 'gave_up', error: 'x' })).toBe('phone: gave up (x)');
  });
});

describe('a signed-out session', () => {
  it('is a 401, or an answer that is not the session', () => {
    expect(looksSignedOut({ status: 401 })).toBe(true);
    expect(looksSignedOut({ status: 500 })).toBe(false);
    expect(looksSignedOut({ status: 0 })).toBe(false);
    expect(looksSignedOut(null, '<html>log in</html>')).toBe(true);
    expect(looksSignedOut(null, { user: 'alex' })).toBe(false);
  });
});
