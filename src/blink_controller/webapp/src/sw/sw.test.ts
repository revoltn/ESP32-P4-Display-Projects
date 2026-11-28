// The service worker's decisions and handlers with mocked events and dependencies. What this does NOT prove: that
// a real browser delivers a push, shows the notification on a locked phone, or loads its picture (live checks).

import { describe, expect, it, vi } from 'vitest';
import { onNotificationClick, onPush, onSubscriptionChange, type Deps } from './handlers';
import {
  cacheableResponse,
  cacheableShell,
  classify,
  dataUrl,
  navigationFallback,
  notificationFor,
  parsePayload,
  pickClient,
  safeUrl,
  snoozeOutcome,
  type ClientLike,
  type ShowOptions,
} from './logic';

const ORIGIN = 'https://hub.example.test';

function makeDeps(over: Partial<Deps> = {}) {
  const shown: { title: string; options: ShowOptions }[] = [];
  const posted: { path: string; body: unknown }[] = [];
  const queued: unknown[] = [];
  const opened: string[] = [];
  const notes: unknown[] = [];
  const deps: Deps = {
    origin: ORIGIN,
    showNotification: async (title, options) => void shown.push({ title, options }),
    fetchPicture: async () => 'data:image/webp;base64,AAAA',
    recordNote: async (n) => void notes.push(n),
    post: async (path, body) => {
      posted.push({ path, body });
      return new Response('{}', { status: 200, headers: { 'Content-Type': 'application/json' } });
    },
    get: async () => new Response(JSON.stringify({ key: 'KEY' }), { status: 200 }),
    queue: async (a) => (queued.push(a), true),
    clients: async () => [],
    openWindow: async (url) => void opened.push(url),
    subscribe: async () => ({ endpoint: 'https://fcm.googleapis.com/fcm/send/new', keys: { p256dh: 'p', auth: 'a' } }),
    now: () => 1_800_000_000_000,
    ...over,
  };
  return { deps, shown, posted, queued, opened, notes };
}

const payload = {
  v: 1, kind: 'alert', title: 'Person at Front', body: 'Front at 10:00', tag: 'event:e1', url: '/events/e1', ts: 1_800_000_000,
  event: 'e1', camera: 'front', image: '/api/v1/push/pic/e1?e=1&s=x', snooze: 'camera:front', id: 3,
};
const pushEvent = (data: unknown) => ({ data: { text: () => (typeof data === 'string' ? data : JSON.stringify(data)) } });

describe('the notification for a push', () => {
  it('carries the title, body, tag, actions, picture and where to go', () => {
    const { title, options } = notificationFor(payload, 'data:image/webp;base64,AAAA');
    expect(title).toBe('Person at Front');
    expect(options).toMatchObject({
      body: 'Front at 10:00', tag: 'event:e1', renotify: true, image: 'data:image/webp;base64,AAAA', timestamp: 1_800_000_000_000,
      icon: '/icons/icon-192.png', badge: '/icons/badge-96.png', silent: false,
      data: { url: '/events/e1', kind: 'alert', event: 'e1', camera: 'front', snooze: 'camera:front' },
    });
    expect(options.actions).toEqual([{ action: 'open', title: 'Open' }, { action: 'snooze', title: 'Snooze 1 hour' }]);
  });

  it('a doorbell press vibrates; health is quiet and has no snooze', () => {
    expect(notificationFor({ kind: 'doorbell', title: 'Doorbell', snooze: 'camera:door' }, null).options.vibrate).toBeDefined();
    const health = notificationFor({ kind: 'health', title: 'Display offline', url: '/system' }, null).options;
    expect(health.silent).toBe(true);
    expect(health.actions).toEqual([{ action: 'open', title: 'Open' }]);
    expect(health.image).toBeUndefined();
  });

  it('a press picture replaces the press notification without ringing again', () => {
    const press = notificationFor({ kind: 'doorbell', title: 'Doorbell', tag: 'event:p1', snooze: 'camera:door' }, null).options;
    const update = notificationFor({ kind: 'doorbell', title: 'Doorbell', tag: 'event:p1', snooze: 'camera:door', update: true }, 'data:image/webp;base64,AAAA').options;
    expect(update.tag).toBe(press.tag);
    expect([press.renotify, press.silent, !!press.vibrate]).toEqual([true, false, true]);
    expect([update.renotify, update.silent, update.vibrate]).toEqual([false, true, undefined]);
    expect(update.image).toBe('data:image/webp;base64,AAAA');
  });

  it('only opens pages of this app', () => {
    for (const bad of ['https://evil.test/', '//evil.test/x', 'javascript:alert(1)', '/\\evil.test', 42, null]) expect(safeUrl(bad)).toBe('/');
    expect(safeUrl('/events/e1')).toBe('/events/e1');
  });

  it('reads a payload that is not JSON as text', () => {
    expect(parsePayload('hello')).toEqual({ body: 'hello' });
    expect(parsePayload(null)).toEqual({});
    expect(notificationFor(parsePayload(null), null).title).toBe('Blink hub');
  });
});

describe('push', () => {
  it('shows the notification with the picture fetched as a data URL and records it in the list', async () => {
    const fetchPicture = vi.fn(async () => 'data:image/webp;base64,AAAA');
    const { deps, shown, notes } = makeDeps({ fetchPicture });
    await onPush(pushEvent(payload), deps);
    expect(fetchPicture).toHaveBeenCalledWith('/api/v1/push/pic/e1?e=1&s=x');
    expect(shown).toHaveLength(1);
    expect(shown[0]!.options.image).toBe('data:image/webp;base64,AAAA');
    expect(notes).toEqual([{ at: 1_800_000_000_000, kind: 'alert', title: 'Person at Front', body: 'Front at 10:00', url: '/events/e1', event: 'e1', camera: 'front', ts: 1_800_000_000 }]);
  });

  it('still shows the text when the picture cannot be had (session expired, offline)', async () => {
    const { deps, shown } = makeDeps({ fetchPicture: async () => Promise.reject(new Error('offline')) });
    await onPush(pushEvent(payload), deps);
    expect(shown[0]!.options.image).toBeUndefined();
    expect(shown[0]!.title).toBe('Person at Front');
  });

  it('never fetches a picture from another site', async () => {
    const fetchPicture = vi.fn(async () => 'x');
    const { deps } = makeDeps({ fetchPicture });
    await onPush(pushEvent({ ...payload, image: 'https://evil.test/p.png' }), deps);
    expect(fetchPicture).not.toHaveBeenCalled();
  });

  it('shows something even for an empty push', async () => {
    const { deps, shown } = makeDeps();
    await onPush({ data: null }, deps);
    expect(shown[0]!.title).toBe('Blink hub');
  });
});

describe('a tap on the notification', () => {
  const click = (action: string, data: unknown = { url: '/events/e1', kind: 'alert', camera: 'front', snooze: 'camera:front' }) => ({
    action, notification: { data, close: vi.fn() },
  });

  it('focuses an open window of the app and sends it to the event', async () => {
    const other: ClientLike = { url: 'https://other.test/', focus: vi.fn(async () => undefined), postMessage: vi.fn() };
    const ours: ClientLike = { url: `${ORIGIN}/timeline`, focus: vi.fn(async () => undefined), postMessage: vi.fn() };
    const { deps, opened } = makeDeps({ clients: async () => [other, ours] });
    const ev = click('');
    expect(await onNotificationClick(ev, deps)).toBe('opened');
    expect(ev.notification.close).toHaveBeenCalled();
    expect(ours.focus).toHaveBeenCalled();
    expect(ours.postMessage).toHaveBeenCalledWith({ t: 'navigate', url: '/events/e1' });
    expect(other.postMessage).not.toHaveBeenCalled();
    expect(opened).toEqual([]);
  });

  it('opens the app when none is open ("Open" too)', async () => {
    const { deps, opened } = makeDeps();
    expect(await onNotificationClick(click('open'), deps)).toBe('opened');
    expect(opened).toEqual(['/events/e1']);
  });

  it('"Snooze 1 hour" snoozes that camera on the hub with the session, for an hour from the tap', async () => {
    const { deps, posted, shown, opened } = makeDeps();
    expect(await onNotificationClick(click('snooze'), deps)).toBe('snoozed');
    expect(posted).toEqual([{ path: '/api/v1/alerts/snooze', body: { scope: 'camera:front', until: 1_800_000_000 + 3600 } }]);
    expect(shown[0]!.title).toBe('Snoozed for 1 hour');
    expect(opened).toEqual([]);
  });

  it('when the session has run out, opens the app instead (the proxy asks for a sign-in)', async () => {
    const { deps, opened, queued } = makeDeps({ post: async () => new Response(null, { status: 302 }) });
    expect(await onNotificationClick(click('snooze'), deps)).toBe('signin');
    expect(opened).toEqual(['/events/e1']);
    expect(queued).toEqual([]);
  });

  it('when the hub cannot be reached, keeps the snooze in the outbox', async () => {
    const { deps, queued, shown } = makeDeps({ post: async () => null });
    expect(await onNotificationClick(click('snooze'), deps)).toBe('queued');
    expect(queued).toEqual([{ kind: 'snooze', scope: 'camera:front', until: 1_800_000_000 + 3600 }]);
    expect(shown[0]!.title).toBe('Snooze waiting to send');
  });

  it('a notification without a snooze scope just opens', async () => {
    const { deps, posted, opened } = makeDeps();
    expect(await onNotificationClick(click('snooze', { url: '/system', kind: 'health' }), deps)).toBe('opened');
    expect(posted).toEqual([]);
    expect(opened).toEqual(['/system']);
  });
});

describe('a new push subscription from the browser', () => {
  it('is given to the hub, naming the endpoint it replaces', async () => {
    const { deps, posted } = makeDeps();
    const ok = await onSubscriptionChange({
      oldSubscription: { endpoint: 'https://fcm.googleapis.com/fcm/send/old' },
      newSubscription: { toJSON: () => ({ endpoint: 'https://fcm.googleapis.com/fcm/send/new2', keys: { p256dh: 'p', auth: 'a' } }) },
    }, deps);
    expect(ok).toBe(true);
    expect(posted).toEqual([{ path: '/api/v1/push/subs', body: { endpoint: 'https://fcm.googleapis.com/fcm/send/new2', keys: { p256dh: 'p', auth: 'a' }, replaces: 'https://fcm.googleapis.com/fcm/send/old' } }]);
  });

  it('subscribes again with the hub key when the browser gave none', async () => {
    const subscribe = vi.fn(async () => ({ endpoint: 'https://fcm.googleapis.com/fcm/send/new', keys: { p256dh: 'p', auth: 'a' } }));
    const { deps, posted } = makeDeps({ subscribe });
    expect(await onSubscriptionChange({ oldSubscription: { endpoint: 'old' }, newSubscription: null }, deps)).toBe(true);
    expect(subscribe).toHaveBeenCalledWith('KEY');
    expect((posted[0]!.body as { replaces: string }).replaces).toBe('old');
  });
});

describe('fetch decisions', () => {
  const precached = new Set(['/assets/index-abc.js', '/manifest.webmanifest']);
  const isPic = (u: URL) => u.pathname.endsWith('/thumb');
  const req = (url: string, mode = 'cors', method = 'GET') => ({ url, mode, method });

  it('sorts requests: page loads, built files, pictures, and leaves the rest (API JSON, other sites) alone', () => {
    expect(classify(req(`${ORIGIN}/timeline`, 'navigate'), ORIGIN, precached, isPic)).toBe('navigate');
    expect(classify(req(`${ORIGIN}/assets/index-abc.js`), ORIGIN, precached, isPic)).toBe('asset');
    expect(classify(req(`${ORIGIN}/api/v1/events/e1/thumb`, 'no-cors'), ORIGIN, precached, isPic)).toBe('picture');
    expect(classify(req(`${ORIGIN}/api/v1/events`), ORIGIN, precached, isPic)).toBe('pass');
    expect(classify(req(`${ORIGIN}/api/v1/events/e1/clip`, 'navigate'), ORIGIN, precached, isPic)).toBe('pass');
    expect(classify(req(`${ORIGIN}/api/v1/events/e1`, 'cors', 'PATCH'), ORIGIN, precached, isPic)).toBe('pass');
    expect(classify(req('https://cdn.test/x.js'), ORIGIN, precached, isPic)).toBe('pass');
  });

  it('keeps only a plain 200 that was not redirected; the shell must be HTML', () => {
    const html = new Response('<html>', { status: 200, headers: { 'Content-Type': 'text/html; charset=utf-8' } });
    expect(cacheableShell(html)).toBe(true);
    expect(cacheableShell(new Response('{}', { status: 200, headers: { 'Content-Type': 'application/json' } }))).toBe(false);
    expect(cacheableResponse(new Response('x', { status: 503 }))).toBe(false);
    expect(cacheableResponse(undefined)).toBe(false);
    const redirected = new Response('<html>login</html>', { status: 200, headers: { 'Content-Type': 'text/html' } });
    Object.defineProperty(redirected, 'redirected', { value: true });
    expect(cacheableShell(redirected)).toBe(false);
    const opaque = new Response(null, { status: 200 });
    Object.defineProperty(opaque, 'type', { value: 'opaqueredirect' });
    expect(cacheableResponse(opaque)).toBe(false);
  });

  it('falls back to the kept shell only when there is no answer or the hub is down', () => {
    expect(navigationFallback(undefined)).toBe(true);
    expect(navigationFallback(new Response(null, { status: 502 }))).toBe(true);
    expect(navigationFallback(new Response(null, { status: 302 }))).toBe(false); // a sign-in: passed through
    expect(navigationFallback(new Response(null, { status: 404 }))).toBe(false);
    expect(navigationFallback(new Response('x', { status: 200 }))).toBe(false);
  });

  it('reads the answer to the worker\'s snooze', () => {
    expect(snoozeOutcome(null)).toBe('unreachable');
    expect(snoozeOutcome(new Response('{}', { status: 200, headers: { 'Content-Type': 'application/json' } }))).toBe('ok');
    expect(snoozeOutcome(new Response('<html>', { status: 200, headers: { 'Content-Type': 'text/html' } }))).toBe('signin');
    expect(snoozeOutcome(new Response(null, { status: 401 }))).toBe('signin');
    expect(snoozeOutcome(new Response(null, { status: 503 }))).toBe('unreachable');
    expect(snoozeOutcome(new Response(null, { status: 422 }))).toBe('refused');
  });

  it('picks a focused window of the app first', () => {
    const a = { url: `${ORIGIN}/`, focused: false, focus: vi.fn(), postMessage: vi.fn() };
    const b = { url: `${ORIGIN}/events`, focused: true, focus: vi.fn(), postMessage: vi.fn() };
    expect(pickClient([a, b], ORIGIN)).toBe(b);
    expect(pickClient([{ ...a, url: 'not a url' }], ORIGIN)).toBeNull();
  });

  it('turns bytes into a data URL', () => {
    expect(dataUrl(new Uint8Array([1, 2, 3]).buffer, 'image/webp')).toBe('data:image/webp;base64,AQID');
  });
});
