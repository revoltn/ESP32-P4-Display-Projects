// The service worker's decisions, as plain functions of their inputs, so they can be tested without a browser
// (src/sw/logic.test.ts). sw.ts wires them to the worker's events.

export const SHELL_URL = '/';
export const NAV_TIMEOUT_MS = 4000;
export const PICTURE_TIMEOUT_MS = 4000;
export const PICTURE_MAX_BYTES = 256 * 1024;
export const SNOOZE_MINUTES = 60;

/** What the hub puts in a push message (hub/blink_hub/webpush.py, build_payload). */
export interface PushPayload {
  v?: number;
  kind?: string;
  title?: string;
  body?: string;
  tag?: string;
  url?: string;
  ts?: number;
  event?: string;
  camera?: string;
  image?: string;
  snooze?: string;
  id?: number;
  /** The same notification again, now with its picture (a doorbell press): replace it without ringing again. */
  update?: boolean;
}

export interface NotificationAction {
  action: string;
  title: string;
}

export interface NotificationData {
  url: string;
  kind: string;
  event?: string;
  camera?: string;
  snooze?: string;
}

export interface ShowOptions {
  body: string;
  tag: string;
  icon: string;
  badge: string;
  image?: string;
  timestamp?: number;
  renotify: boolean;
  requireInteraction: boolean;
  silent: boolean;
  vibrate?: number[];
  actions: NotificationAction[];
  data: NotificationData;
}

/** Only a page of this app may be opened from a notification (never another site). */
export function safeUrl(url: unknown): string {
  if (typeof url !== 'string' || !url.startsWith('/') || url.startsWith('//') || url.includes('\\')) return '/';
  return url;
}

export function parsePayload(text: string | null): PushPayload {
  if (!text) return {};
  try {
    const doc: unknown = JSON.parse(text);
    return doc && typeof doc === 'object' ? (doc as PushPayload) : { body: String(text) };
  } catch {
    return { body: text.slice(0, 240) };
  }
}

/** The notification for a push message: title, and everything showNotification takes. */
export function notificationFor(p: PushPayload, picture: string | null): { title: string; options: ShowOptions } {
  const kind = typeof p.kind === 'string' ? p.kind : 'alert';
  const doorbell = kind === 'doorbell';
  const update = p.update === true;
  const actions: NotificationAction[] = [{ action: 'open', title: 'Open' }];
  if (p.snooze) actions.push({ action: 'snooze', title: 'Snooze 1 hour' });
  const options: ShowOptions = {
    body: p.body ?? '',
    tag: p.tag ?? `blink-${kind}`,
    icon: '/icons/icon-192.png',
    badge: '/icons/badge-96.png',
    renotify: !update, // a repeat with the same tag replaces the old one and still alerts; an update only replaces it
    requireInteraction: false,
    silent: kind === 'health' || kind === 'notice' || update,
    actions,
    data: { url: safeUrl(p.url), kind, event: p.event, camera: p.camera, snooze: p.snooze },
  };
  if (picture) options.image = picture;
  if (typeof p.ts === 'number') options.timestamp = p.ts * 1000;
  if (doorbell && !update) options.vibrate = [200, 100, 200, 100, 400];
  return { title: p.title || 'Blink hub', options };
}

/** A copy of an answer is kept only when it is the real thing: same origin, 200, not redirected (never a sign-in page). */
export function cacheableResponse(res: Response | undefined): boolean {
  return !!res && res.status === 200 && !res.redirected && (res.type === 'basic' || res.type === 'default');
}

/** The app shell must also be HTML. */
export function cacheableShell(res: Response | undefined): boolean {
  return cacheableResponse(res) && (res?.headers.get('content-type') ?? '').toLowerCase().includes('text/html');
}

/** What a navigation gets: the network's answer, unless there is none or the hub is down behind the proxy. */
export function navigationFallback(res: Response | undefined): boolean {
  if (!res) return true;
  return res.status === 502 || res.status === 503 || res.status === 504;
}

export type FetchKind = 'navigate' | 'asset' | 'picture' | 'pass';

/** How the worker treats a request: the shell for page loads, the precache for built files, the picture cache, or not at all. */
export function classify(
  req: { method: string; mode: string; url: string },
  origin: string,
  precached: ReadonlySet<string>,
  isPicture: (url: URL) => boolean,
): FetchKind {
  if (req.method !== 'GET') return 'pass';
  const url = new URL(req.url);
  if (url.origin !== origin) return 'pass';
  if (req.mode === 'navigate') return url.pathname.startsWith('/api/') ? 'pass' : 'navigate';
  if (precached.has(url.pathname)) return 'asset';
  if (isPicture(url)) return 'picture';
  return 'pass'; // API JSON is the page's business (lib/offline), never cached here
}

/** Bytes to a data: URL (the notification shows the picture without fetching it again, so no session is needed then). */
export function dataUrl(bytes: ArrayBuffer, type: string): string {
  const view = new Uint8Array(bytes);
  let text = '';
  for (let i = 0; i < view.length; i += 0x8000) text += String.fromCharCode(...view.subarray(i, i + 0x8000));
  return `data:${type};base64,${btoa(text)}`;
}

export type SnoozeOutcome = 'ok' | 'signin' | 'unreachable' | 'refused';

/** How the answer to the worker's snooze request reads (it is sent with the person's session cookie, redirect: manual). */
export function snoozeOutcome(res: Response | null): SnoozeOutcome {
  if (!res) return 'unreachable';
  if (res.type === 'opaqueredirect' || (res.status >= 300 && res.status < 400) || res.status === 401) return 'signin';
  if (res.ok && (res.headers.get('content-type') ?? '').includes('text/html')) return 'signin';
  if (res.ok) return 'ok';
  if (res.status === 502 || res.status === 503 || res.status === 504) return 'unreachable';
  return 'refused';
}

export interface ClientLike {
  url: string;
  focused?: boolean;
  focus(): Promise<unknown>;
  postMessage(msg: unknown): void;
}

/** Which open window a tap goes to: a focused one of this app, else any. */
export function pickClient(clients: readonly ClientLike[], origin: string): ClientLike | null {
  const ours = clients.filter((c) => {
    try {
      return new URL(c.url).origin === origin;
    } catch {
      return false;
    }
  });
  return ours.find((c) => c.focused) ?? ours[0] ?? null;
}
