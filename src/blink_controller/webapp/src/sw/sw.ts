// The service worker: built by vite.config.ts (plugin "blink-sw") into dist/sw.js, one file at the site root, with
// the list of built files and a version stamped in. Hand-written, no library (kents_plan_v02 1.2).
//
// - install: keep the app shell ("/") and every built file under a cache named for this version. A shell that
//   comes back redirected (a sign-in page) or not as HTML fails the install: the old worker stays.
// - activate: delete the caches of older versions, take control of open pages.
// - fetch: page loads ask the network first (4 s) and fall back to the kept shell when there is no answer or the
//   proxy says the hub is down; a redirect (a sign-in) passes through untouched and is never kept. Built files
//   come from the cache. Pictures (thumbnails, stills) ask the network first and keep a copy (30 MB, least
//   recently used out). Everything else, the API's JSON included, is not touched here.
// - push, notificationclick, pushsubscriptionchange: handlers.ts.
// - message: "skip-waiting" (the page's "Reload" on a new version).

import { all, del, get, put, STORES } from '../lib/offline/idb';
import { addNote } from '../lib/offline/notes';
import type { OutboxItem } from '../lib/offline/outbox';
import { THUMB_CACHE } from '../lib/offline/store';
import { isPictureUrl, ThumbStore, type ThumbEntry } from '../lib/offline/thumbs';
import { onNotificationClick, onPush, onSubscriptionChange, type Deps } from './handlers';
import {
  cacheableResponse,
  cacheableShell,
  classify,
  dataUrl,
  NAV_TIMEOUT_MS,
  navigationFallback,
  PICTURE_MAX_BYTES,
  PICTURE_TIMEOUT_MS,
  SHELL_URL,
  type ClientLike,
  type ShowOptions,
} from './logic';

declare const __SW_VERSION__: string;
declare const __PRECACHE__: string[];

interface ExtendableEventLike extends Event {
  waitUntil(p: Promise<unknown>): void;
}
interface FetchEventLike extends ExtendableEventLike {
  request: Request;
  respondWith(r: Promise<Response> | Response): void;
}
interface PushEventLike extends ExtendableEventLike {
  data: { text(): string } | null;
}
interface ClickEventLike extends ExtendableEventLike {
  action: string;
  notification: Notification;
}
interface SubChangeEventLike extends ExtendableEventLike {
  oldSubscription: PushSubscription | null;
  newSubscription: PushSubscription | null;
}
interface MessageEventLike extends ExtendableEventLike {
  data: unknown;
}
interface WindowClientLike extends ClientLike {
  focused: boolean;
}
interface WorkerScope {
  location: Location;
  registration: ServiceWorkerRegistration;
  clients: {
    matchAll(options: { type: 'window'; includeUncontrolled: boolean }): Promise<WindowClientLike[]>;
    openWindow(url: string): Promise<unknown>;
    claim(): Promise<void>;
  };
  skipWaiting(): Promise<void>;
  addEventListener(type: 'install' | 'activate', fn: (e: ExtendableEventLike) => void): void;
  addEventListener(type: 'fetch', fn: (e: FetchEventLike) => void): void;
  addEventListener(type: 'push', fn: (e: PushEventLike) => void): void;
  addEventListener(type: 'notificationclick', fn: (e: ClickEventLike) => void): void;
  addEventListener(type: 'pushsubscriptionchange', fn: (e: SubChangeEventLike) => void): void;
  addEventListener(type: 'message', fn: (e: MessageEventLike) => void): void;
}

const sw = self as unknown as WorkerScope;
const VERSION = __SW_VERSION__;
const SHELL_CACHE = `blink-shell-${VERSION}`;
const ORIGIN = sw.location.origin;
const PRECACHE = new Set<string>(__PRECACHE__);

// ---- install and activate ------------------------------------------------------------------------------

async function precache(): Promise<void> {
  const cache = await caches.open(SHELL_CACHE);
  const shell = await fetch(SHELL_URL, { credentials: 'same-origin', redirect: 'manual', cache: 'no-store' });
  if (!cacheableShell(shell)) throw new Error('the app shell did not come back as a plain page (signed out?)');
  await cache.put(SHELL_URL, shell);
  for (const path of PRECACHE) {
    const res = await fetch(path, { credentials: 'same-origin', redirect: 'manual', cache: 'no-store' });
    if (!cacheableResponse(res)) throw new Error(`could not keep ${path} (${res.status})`);
    await cache.put(path, res);
  }
}

sw.addEventListener('install', (event) => {
  event.waitUntil(precache());
});

sw.addEventListener('activate', (event) => {
  event.waitUntil(
    (async () => {
      for (const name of await caches.keys()) {
        if (name.startsWith('blink-shell-') && name !== SHELL_CACHE) await caches.delete(name);
      }
      await sw.clients.claim();
    })(),
  );
});

// ---- fetch ---------------------------------------------------------------------------------------------

function timeout(ms: number): Promise<undefined> {
  return new Promise((resolve) => setTimeout(() => resolve(undefined), ms));
}

async function shell(): Promise<Response | undefined> {
  return (await caches.open(SHELL_CACHE)).match(SHELL_URL);
}

async function navigate(req: Request): Promise<Response> {
  const network = fetch(req).catch(() => undefined);
  const first = await Promise.race([network, timeout(NAV_TIMEOUT_MS)]);
  if (first !== undefined && !navigationFallback(first)) return first; // includes a redirect to the sign-in page
  const kept = await shell();
  if (kept) return kept;
  const late = await network; // nothing kept yet: wait for the network after all
  return late ?? Response.error();
}

async function asset(req: Request): Promise<Response> {
  const kept = await (await caches.open(SHELL_CACHE)).match(new URL(req.url).pathname);
  return kept ?? fetch(req);
}

const index = {
  get: (url: string) => get<ThumbEntry>(STORES.thumbs, url),
  put: (entry: ThumbEntry) => put(STORES.thumbs, entry),
  delete: (url: string) => del(STORES.thumbs, url),
  all: () => all<ThumbEntry>(STORES.thumbs),
};
const pictureCache = {
  match: async (url: string) => (await caches.open(THUMB_CACHE)).match(url),
  put: async (url: string, res: Response) => (await caches.open(THUMB_CACHE)).put(url, res),
  delete: async (url: string) => (await caches.open(THUMB_CACHE)).delete(url),
};
const thumbs = new ThumbStore(pictureCache, index);

async function picture(req: Request, event: FetchEventLike): Promise<Response> {
  const network = fetch(req).catch(() => undefined);
  const first = await Promise.race([network, timeout(PICTURE_TIMEOUT_MS)]);
  if (first && first.ok) {
    event.waitUntil(thumbs.remember(req.url, first.clone()).catch(() => undefined));
    return first;
  }
  if (first && !navigationFallback(first)) return first; // a 404, a sign-in redirect: as it is, never kept
  const kept = await thumbs.lookup(req.url).catch(() => undefined);
  if (kept) return kept;
  return (await network) ?? new Response(null, { status: 504, statusText: 'Offline' });
}

sw.addEventListener('fetch', (event) => {
  const kind = classify(event.request, ORIGIN, PRECACHE, (url) => isPictureUrl(url, ORIGIN));
  if (kind === 'navigate') event.respondWith(navigate(event.request));
  else if (kind === 'asset') event.respondWith(asset(event.request));
  else if (kind === 'picture') event.respondWith(picture(event.request, event));
});

// ---- notifications -------------------------------------------------------------------------------------

async function fetchPicture(path: string): Promise<string | null> {
  const res = await Promise.race([
    fetch(path, { credentials: 'same-origin', redirect: 'manual' }).catch(() => undefined),
    timeout(PICTURE_TIMEOUT_MS),
  ]);
  if (!res || !cacheableResponse(res)) return null;
  const type = res.headers.get('content-type') ?? '';
  if (!type.startsWith('image/')) return null;
  const bytes = await res.arrayBuffer();
  return bytes.byteLength > PICTURE_MAX_BYTES ? null : dataUrl(bytes, type);
}

async function send(method: 'GET' | 'POST', path: string, body?: unknown): Promise<Response | null> {
  try {
    return await fetch(path, {
      method,
      credentials: 'same-origin',
      redirect: 'manual',
      headers: body === undefined ? { Accept: 'application/json' } : { Accept: 'application/json', 'Content-Type': 'application/json' },
      body: body === undefined ? undefined : JSON.stringify(body),
    });
  } catch {
    return null;
  }
}

async function queue(action: OutboxItem['action'], label: string): Promise<boolean> {
  const owner = await get<{ key: string; value: string }>(STORES.meta, 'owner').catch(() => undefined);
  if (!owner) return false;
  await put<OutboxItem>(STORES.outbox, { user: owner.value, at: Date.now(), label, action });
  return true;
}

function base64UrlToBytes(text: string): Uint8Array<ArrayBuffer> {
  const b64 = text.replace(/-/g, '+').replace(/_/g, '/') + '='.repeat((4 - (text.length % 4)) % 4);
  const raw = atob(b64);
  const out = new Uint8Array(new ArrayBuffer(raw.length));
  for (let i = 0; i < raw.length; i += 1) out[i] = raw.charCodeAt(i);
  return out;
}

const deps: Deps = {
  origin: ORIGIN,
  showNotification: (title: string, options: ShowOptions) => sw.registration.showNotification(title, options as NotificationOptions),
  fetchPicture,
  recordNote: async (note) => {
    await addNote(note);
    for (const c of await sw.clients.matchAll({ type: 'window', includeUncontrolled: true })) c.postMessage({ t: 'note' });
  },
  post: (path, body) => send('POST', path, body),
  get: (path) => send('GET', path),
  queue,
  clients: () => sw.clients.matchAll({ type: 'window', includeUncontrolled: true }),
  openWindow: (url) => sw.clients.openWindow(url),
  subscribe: async (key) => {
    const sub = await sw.registration.pushManager.subscribe({ userVisibleOnly: true, applicationServerKey: base64UrlToBytes(key) });
    return sub.toJSON();
  },
  now: () => Date.now(),
};

sw.addEventListener('push', (event) => {
  event.waitUntil(onPush(event, deps));
});

sw.addEventListener('notificationclick', (event) => {
  event.waitUntil(onNotificationClick(event, deps));
});

sw.addEventListener('pushsubscriptionchange', (event) => {
  event.waitUntil(onSubscriptionChange(event, deps));
});

sw.addEventListener('message', (event) => {
  // "cleared" needs nothing here: the worker holds no copy in memory; the page already emptied the caches.
  const msg = event.data as { t?: string } | null;
  if (msg?.t === 'skip-waiting') event.waitUntil(sw.skipWaiting());
});
