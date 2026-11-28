// Alerts, pure parts: toasts, the dashboard tile highlight, the detector's record and plain-words
// texts. Nothing here touches React, the network or the clock (callers pass `now`), so it is easy
// to test. state/alerts.tsx wires it to the hub's messages.

import type { AlertLabel, EventNotification, HoldReason } from '../api/types';

/**
 * An `alert` or `doorbell` message as the page reads it. The contract gives `doorbell` only camera
 * and ts; the hub may add event, label and title to it, so every extra member is optional here.
 */
export interface AlertLike {
  t: 'alert' | 'doorbell';
  camera: string;
  ts: number;
  kind?: 'motion' | 'doorbell';
  event?: string | null;
  label?: string | null;
  title?: string | null;
  still?: string | null;
  etag?: string | null;
  rule?: string | null;
}

// ---- toasts ---------------------------------------------------------------------------------------

export const MAX_TOASTS = 4;
export const TOAST_MS = 10_000;
export const DOORBELL_TOAST_MS = 20_000;

export interface Toast {
  id: string;
  /** 'health': a quiet notice from the health watch (lib/health.ts): no sound, no tile, links to the System page. */
  kind: 'motion' | 'doorbell' | 'health';
  camera: string;
  event: string | null;
  title: string | null;
  label: string | null;
  still: string | null;
  etag: string | null;
  ts: number;
  /** When the page heard of it, epoch ms. */
  at: number;
  /** Health notices: the hub's sentence, and the level (ok = recovered). */
  text?: string | null;
  level?: 'ok' | 'warn' | 'bad' | null;
}

export type ToastAction =
  | { type: 'push'; toast: Toast }
  | { type: 'dismiss'; id: string }
  | { type: 'clear' }
  /** A press's picture arrived after its toast (hub doorbell_shot.py): show it, keep everything else. */
  | { type: 'still'; event: string; still: string; etag?: string | null };

/** A quiet toast for a `health` message. `title` is the check's name. */
export function toastFromHealth(
  msg: { check: string; level: 'ok' | 'warn' | 'bad'; text: string; ts: number },
  title: string,
  now: number,
): Toast {
  return {
    id: `health:${msg.check}:${msg.ts}`,
    kind: 'health',
    camera: '',
    event: null,
    title: msg.level === 'ok' ? `${title}: recovered` : title,
    label: null,
    still: null,
    etag: null,
    ts: msg.ts,
    at: now,
    text: msg.text,
    level: msg.level,
  };
}

/** A toast for an `alert` or `doorbell` message. */
export function toastFromMessage(msg: AlertLike, now: number): Toast {
  const rest = msg;
  const event = rest.event ?? null;
  return {
    id: event ? `ev:${event}` : `${msg.t}:${msg.camera}:${msg.ts}`,
    kind: msg.t === 'doorbell' ? 'doorbell' : (rest.kind ?? 'motion') === 'doorbell' ? 'doorbell' : 'motion',
    camera: msg.camera,
    event,
    title: rest.title ?? null,
    label: rest.label ?? null,
    still: rest.still ?? null,
    etag: rest.etag ?? null,
    ts: msg.ts,
    at: now,
  };
}

/**
 * Newest first, at most MAX_TOASTS. The same event again replaces its toast (the doorbell message
 * and the alert for one press arrive close together), and a doorbell alert that follows a bare
 * doorbell message from the same camera within 30 s takes its place.
 */
export function toastReducer(state: Toast[], action: ToastAction): Toast[] {
  switch (action.type) {
    case 'push': {
      const t = action.toast;
      const rest = state.filter(
        (x) => x.id !== t.id && !(x.kind === 'doorbell' && t.kind === 'doorbell' && x.camera === t.camera && x.event === null && t.at - x.at < 30_000),
      );
      return [t, ...rest].slice(0, MAX_TOASTS);
    }
    case 'dismiss':
      return state.filter((x) => x.id !== action.id);
    case 'clear':
      return state.length ? [] : state;
    case 'still': {
      const id = `ev:${action.event}`;
      if (!state.some((x) => x.id === id && !x.still)) return state;
      return state.map((x) => (x.id === id ? { ...x, still: action.still, etag: action.etag ?? null } : x));
    }
  }
}

export function toastLifetimeMs(t: Toast): number {
  return t.kind === 'doorbell' ? DOORBELL_TOAST_MS : TOAST_MS;
}

/** What the page says about an alert: the hub's title, or a plain fallback. */
export function toastHeadline(t: Pick<Toast, 'kind' | 'title' | 'label'>, cameraName: string): string {
  if (t.title) return t.title;
  if (t.kind === 'doorbell') return `Doorbell at ${cameraName}`;
  return `${t.label ? capitalize(t.label) : 'Movement'} at ${cameraName}`;
}

export function capitalize(text: string): string {
  return text ? text.charAt(0).toUpperCase() + text.slice(1) : text;
}

// ---- the dashboard highlight ------------------------------------------------------------------------

/**
 * What a camera's tile shows, strongest first: a doorbell press (green, with the bell), immediate movement
 * from Blink push (quiet green) and a fresh clip from the Sync Module's queue (quiet light yellow). A weaker one
 * never replaces a stronger one that is still on; a same or stronger one replaces it and restarts the clock.
 */
export type HighlightKind = 'doorbell' | 'motion' | 'clip';

export const PRIORITY: Record<HighlightKind, number> = { clip: 1, motion: 2, doorbell: 3 };

/** The camera's highlight seconds as the hub sends them (`hl` on the camera list): 0 = that highlight is off. */
export interface CameraHl {
  bell_s: number;
  mov_s: number;
  clip_s: number;
}

/** Used for a camera whose settings have not arrived (an older hub, or not loaded yet): everything on, 30 s. */
export const DEFAULT_HL: CameraHl = { bell_s: 30, mov_s: 30, clip_s: 30 };

/** A clip alert older than this (clip start to now, seconds) marks nothing: a backlog never highlights. */
export const ALERT_HL_MAX_AGE_S = 240;

export interface Highlight {
  camera: string;
  kind: HighlightKind;
  /** When it began and when it ends, epoch ms. */
  from: number;
  until: number;
  event: string | null;
  /** The event's own time, epoch seconds. */
  ts: number;
  label: string | null;
  title: string | null;
}

export interface HighlightState {
  active: Record<string, Highlight>;
  /** Per camera, what the user tapped away, so the same event arriving again does not bring it back. */
  dismissed: Record<string, { event: string | null; ts: number }>;
}

export const EMPTY_HIGHLIGHTS: HighlightState = { active: {}, dismissed: {} };

/** `event` as the page reads it (only what the highlight needs). */
export interface EventLike {
  camera?: string | null;
  kind: 'motion' | 'doorbell' | 'system';
  event: string;
  ts: number;
  src?: 'clip' | 'push' | null;
  fresh?: boolean | null;
}

export type HighlightAction =
  | { type: 'alert'; msg: AlertLike; now: number; hl: CameraHl }
  | { type: 'doorbell'; msg: AlertLike; now: number; hl: CameraHl }
  | { type: 'motion'; camera: string; ts: number; now: number; hl: CameraHl }
  | { type: 'clip'; msg: EventLike; now: number; hl: CameraHl }
  | { type: 'clear'; camera: string }
  | { type: 'expire'; now: number };

export function isActive(h: Highlight | undefined, now: number): h is Highlight {
  return !!h && now < h.until;
}

function isDismissed(state: HighlightState, camera: string, event: string | null, ts: number): boolean {
  const d = state.dismissed[camera];
  if (!d) return false;
  return event !== null && d.event !== null ? event === d.event : ts <= d.ts;
}

/** Same or stronger replaces and restarts the clock; a weaker one never takes over from one that is on. */
function offer(state: HighlightState, next: Highlight, seconds: number, now: number): HighlightState {
  if (seconds <= 0) return state;
  if (isDismissed(state, next.camera, next.event, next.ts)) return state;
  const prev = state.active[next.camera];
  if (isActive(prev, now) && PRIORITY[prev.kind] > PRIORITY[next.kind]) return state;
  return { ...state, active: { ...state.active, [next.camera]: { ...next, from: now, until: now + seconds * 1000 } } };
}

const blank = { label: null, title: null, event: null } as const;

export function highlightReducer(state: HighlightState, action: HighlightAction): HighlightState {
  switch (action.type) {
    case 'alert': {
      const { msg, now, hl } = action;
      const doorbell = msg.kind === 'doorbell';
      if (!doorbell && now / 1000 - msg.ts > ALERT_HL_MAX_AGE_S) return state;
      return offer(
        state,
        { camera: msg.camera, kind: doorbell ? 'doorbell' : 'clip', from: now, until: now, event: msg.event ?? null, ts: msg.ts, label: msg.label ?? null, title: msg.title ?? null },
        doorbell ? hl.bell_s : hl.clip_s,
        now,
      );
    }
    case 'doorbell': {
      const { msg, now, hl } = action;
      return offer(
        state,
        { camera: msg.camera, kind: 'doorbell', from: now, until: now, event: msg.event ?? null, ts: msg.ts, label: msg.label ?? null, title: msg.title ?? null },
        hl.bell_s,
        now,
      );
    }
    case 'motion':
      return offer(state, { ...blank, camera: action.camera, kind: 'motion', from: action.now, until: action.now, ts: action.ts }, action.hl.mov_s, action.now);
    case 'clip': {
      // Only a fresh motion clip from the queue; a press recorded from push, a backlog clip and system events never.
      const { msg, now, hl } = action;
      if (!msg.camera || msg.kind !== 'motion' || msg.src !== 'clip' || msg.fresh !== true) return state;
      return offer(state, { ...blank, camera: msg.camera, kind: 'clip', from: now, until: now, event: msg.event, ts: msg.ts }, hl.clip_s, now);
    }
    case 'clear': {
      const h = state.active[action.camera];
      if (!h) return state;
      const { [action.camera]: _gone, ...active } = state.active;
      return { active, dismissed: { ...state.dismissed, [action.camera]: { event: h.event, ts: h.ts } } };
    }
    case 'expire': {
      const keep = Object.entries(state.active).filter(([, h]) => isActive(h, action.now));
      return keep.length === Object.keys(state.active).length ? state : { ...state, active: Object.fromEntries(keep) };
    }
  }
}

/**
 * The text of the pill: what the detector or the rule said (label, else title), else "Movement" for immediate
 * movement and "Clip · Movement" for a fresh clip; none for a doorbell press (it has the bell).
 * The tile already names its camera, so a title ending in " at <camera>" loses that ending.
 */
export function pillText(h: Pick<Highlight, 'kind' | 'label' | 'title'>, cameraName = ''): string | null {
  if (h.kind === 'doorbell') return null;
  if (h.label) return capitalize(h.label);
  if (h.title) {
    const tail = ` at ${cameraName}`;
    const short = cameraName && h.title.toLowerCase().endsWith(tail.toLowerCase()) ? h.title.slice(0, -tail.length) : h.title;
    return short.trim() || h.title;
  }
  return h.kind === 'clip' ? 'Clip · Movement' : 'Movement';
}

/** "now", "45s", "3m", "2h": short enough for a pill. */
export function shortAge(seconds: number): string {
  const s = Math.max(0, Math.round(seconds));
  if (s < 10) return 'now';
  if (s < 60) return `${s}s`;
  if (s < 3600) return `${Math.floor(s / 60)}m`;
  if (s < 86400) return `${Math.floor(s / 3600)}h`;
  return `${Math.floor(s / 86400)}d`;
}

// ---- the detector's record -----------------------------------------------------------------------

export interface DetectedBox {
  kind: string;
  /** The model's own class, e.g. "car", "dog". */
  label: string;
  score: number;
  /** x, y, width, height as fractions of the picture. */
  box: [number, number, number, number];
}

export interface Analysis {
  state: 'done' | 'running' | 'skipped' | 'none';
  skipped: string | null;
  partial: boolean;
  /** Boxes in the best frame (the picture the hub keeps as the event's best still). */
  boxes: DetectedBox[];
  bestKind: string | null;
  bestScore: number | null;
}

function box4(raw: unknown): [number, number, number, number] | null {
  if (!Array.isArray(raw) || raw.length < 4) return null;
  const n = raw.slice(0, 4).map(Number);
  if (n.some((v) => !Number.isFinite(v))) return null;
  return [n[0]!, n[1]!, n[2]!, n[3]!];
}

/** Read `events.data.analysis` (hub detect.analysis_dict) defensively: the shape may grow. */
export function parseAnalysis(raw: unknown): Analysis {
  const none: Analysis = { state: 'none', skipped: null, partial: false, boxes: [], bestKind: null, bestScore: null };
  if (!raw || typeof raw !== 'object') return none;
  const a = raw as Record<string, unknown>;
  if (typeof a.skipped === 'string') return { ...none, state: 'skipped', skipped: a.skipped };
  if (a.state === 'running') return { ...none, state: 'running' };
  const best = a.best && typeof a.best === 'object' ? (a.best as Record<string, unknown>) : null;
  const bestBox = best ? box4(best.b) : null;
  const bestFrame = best && typeof best.f === 'number' ? best.f : null;
  const boxes: DetectedBox[] = [];
  if (Array.isArray(a.hits) && bestFrame !== null) {
    for (const h of a.hits) {
      if (!h || typeof h !== 'object') continue;
      const hit = h as Record<string, unknown>;
      const b = box4(hit.b);
      if (hit.f === bestFrame && b) {
        boxes.push({ kind: String(hit.k ?? ''), label: String(hit.l ?? hit.k ?? ''), score: Number(hit.s ?? 0), box: b });
      }
    }
  }
  if (boxes.length === 0 && best && bestBox) {
    boxes.push({ kind: String(best.k ?? ''), label: String(best.k ?? ''), score: Number(best.s ?? 0), box: bestBox });
  }
  return {
    state: a.state === 'done' ? 'done' : 'none',
    skipped: null,
    partial: a.partial === true,
    boxes,
    bestKind: best && typeof best.k === 'string' ? best.k : null,
    bestScore: best && typeof best.s === 'number' ? best.s : null,
  };
}

export function skippedText(reason: string | null): string {
  switch (reason) {
    case 'no_model':
      return 'the detection model is not installed on the hub';
    case 'no_opencv':
      return 'the detector software is not installed on the hub';
    case 'bad_model':
      return 'the detection model file could not be loaded';
    case 'crashed':
      return 'the detector stopped while looking at this clip, so it was not tried again';
    default:
      return reason ? `the detector was not used (${reason})` : 'the detector was not used';
  }
}

export const LABELS: AlertLabel[] = ['person', 'vehicle', 'animal'];

export function labelText(label: string): string {
  return capitalize(label);
}

// ---- "why was I not told" -----------------------------------------------------------------------

/** Plain words for a held-back alert. */
export function holdReasonText(reason: HoldReason | null): string {
  switch (reason) {
    case 'backlog':
      return 'older than the age limit (10 minutes unless changed), so it was not announced';
    case 'snoozed':
      return 'snoozed';
    case 'cooldown':
      return 'cooldown: this camera had just alerted';
    case 'cooldown_global':
      return 'cooldown: another camera had just alerted';
    case 'press_dedupe':
      return 'the doorbell press just before it already announced this visit';
    case 'rate_limit':
      return 'too many messages this hour';
    default:
      return reason ? reason.replace(/_/g, ' ') : 'held back';
  }
}

export function deliveryText(d: { target: string; state: string; error?: string | null; kind?: string }): string {
  // A doorbell press's picture follow-up is its own line: "phone (picture): sent".
  if (d.kind === 'picture') return deliveryText({ ...d, kind: undefined, target: `${d.target} (picture)` });
  switch (d.state) {
    case 'sent':
      return `${d.target}: sent`;
    case 'pending':
      return `${d.target}: waiting to send`;
    case 'retry':
      return `${d.target}: trying again${d.error ? ` (${d.error})` : ''}`;
    case 'failed':
      return `${d.target}: failed${d.error ? ` (${d.error})` : ''}`;
    case 'gave_up':
      return `${d.target}: gave up${d.error ? ` (${d.error})` : ''}`;
    default:
      return `${d.target}: ${d.state}`;
  }
}

export function notificationSummary(n: EventNotification): string {
  return n.fired ? 'Announced' : `Held back: ${holdReasonText(n.reason)}`;
}

// ---- the sign-in notice ----------------------------------------------------------------------------

/** Pages that read the session answer 401 when it has run out; a login page that is not JSON means the same. */
export function looksSignedOut(error: unknown, data?: unknown): boolean {
  if (error && typeof error === 'object' && 'status' in error) {
    const status = (error as { status: number }).status;
    return status === 401;
  }
  if (!error && data !== undefined) return typeof data === 'string' || data === null || typeof (data as { user?: unknown }).user !== 'string';
  return false;
}
