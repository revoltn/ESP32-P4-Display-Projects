// The worker's event handlers for push, notificationclick and pushsubscriptionchange, written against a small
// set of dependencies (Deps) so tests drive them with fakes (src/sw/handlers.test.ts). sw.ts passes the real ones.

import type { NoteRecord } from '../lib/offline/notes';
import type { OutboxAction } from '../lib/offline/outbox';
import {
  notificationFor,
  parsePayload,
  pickClient,
  safeUrl,
  SNOOZE_MINUTES,
  snoozeOutcome,
  type ClientLike,
  type NotificationData,
  type ShowOptions,
} from './logic';

export interface Deps {
  origin: string;
  showNotification(title: string, options: ShowOptions): Promise<void>;
  /** A picture link from the payload, fetched now, as a data: URL; null when it cannot be had. */
  fetchPicture(url: string): Promise<string | null>;
  recordNote(note: NoteRecord): Promise<void>;
  /** POST with the person's session; null when there was no answer. */
  post(path: string, body: unknown): Promise<Response | null>;
  get(path: string): Promise<Response | null>;
  queue(action: OutboxAction, label: string): Promise<boolean>;
  clients(): Promise<ClientLike[]>;
  openWindow(url: string): Promise<unknown>;
  /** The current push subscription's replacement (pushsubscriptionchange). */
  subscribe(applicationServerKey: string): Promise<PushSubscriptionJSON | null>;
  now(): number;
}

export interface PushEventLike {
  data: { text(): string } | null;
}

export async function onPush(event: PushEventLike, deps: Deps): Promise<void> {
  let text: string | null = null;
  try {
    text = event.data ? event.data.text() : null;
  } catch {
    text = null;
  }
  const payload = parsePayload(text);
  let picture: string | null = null;
  if (typeof payload.image === 'string' && payload.image.startsWith('/')) {
    try {
      picture = await deps.fetchPicture(payload.image);
    } catch {
      picture = null; // the text still goes out
    }
  }
  const { title, options } = notificationFor(payload, picture);
  await Promise.all([
    deps.showNotification(title, options),
    deps.recordNote({
      at: deps.now(), kind: options.data.kind, title, body: options.body, url: options.data.url,
      ...(payload.event ? { event: payload.event } : {}), ...(payload.camera ? { camera: payload.camera } : {}),
      ...(typeof payload.ts === 'number' ? { ts: payload.ts } : {}),
    }).catch(() => undefined),
  ]);
}

export interface ClickEventLike {
  action: string;
  notification: { data: unknown; close(): void; title?: string };
}

/** Open (or focus) the app at the notification's page. A window already open is told to go there. */
export async function openApp(url: string, deps: Deps): Promise<void> {
  const target = safeUrl(url);
  const client = pickClient(await deps.clients(), deps.origin);
  if (client) {
    await client.focus();
    client.postMessage({ t: 'navigate', url: target });
    return;
  }
  await deps.openWindow(target);
}

export async function onNotificationClick(event: ClickEventLike, deps: Deps): Promise<'opened' | 'snoozed' | 'queued' | 'signin' | 'refused'> {
  event.notification.close();
  const data = (event.notification.data ?? {}) as Partial<NotificationData>;
  const url = safeUrl(data.url);
  if (event.action !== 'snooze' || !data.snooze) {
    await openApp(url, deps);
    return 'opened';
  }
  const until = Math.round(deps.now() / 1000 + SNOOZE_MINUTES * 60);
  const label = `Snooze ${data.camera ? 'this camera' : 'alerts'} for 1 hour`;
  const outcome = snoozeOutcome(await deps.post('/api/v1/alerts/snooze', { scope: data.snooze, until }));
  const done = { body: '', icon: '/icons/icon-192.png', badge: '/icons/badge-96.png', renotify: false, requireInteraction: false, silent: true, actions: [] };
  switch (outcome) {
    case 'ok':
      await deps.showNotification('Snoozed for 1 hour', { ...done, tag: 'snooze', body: 'Alerts from this camera are held back for an hour.', data: { url: '/', kind: 'notice' } });
      return 'snoozed';
    case 'unreachable':
      if (await deps.queue({ kind: 'snooze', scope: data.snooze, until }, label)) {
        await deps.showNotification('Snooze waiting to send', {
          ...done, tag: 'snooze', body: 'The hub cannot be reached; the snooze is sent when the app next reaches it.', data: { url: '/', kind: 'notice' },
        });
        return 'queued';
      }
      await openApp(url, deps);
      return 'signin';
    case 'signin':
      // The session ran out: the worker cannot act for the person. Open the app; the proxy asks for a sign-in.
      await openApp(url, deps);
      return 'signin';
    default:
      await openApp(url, deps);
      return 'refused';
  }
}

export interface SubscriptionChangeLike {
  oldSubscription: { endpoint: string } | null;
  newSubscription: { toJSON(): PushSubscriptionJSON } | null;
}

/** The browser replaced the subscription: make a new one if needed and tell the hub, naming the old endpoint. */
export async function onSubscriptionChange(event: SubscriptionChangeLike, deps: Deps): Promise<boolean> {
  let sub: PushSubscriptionJSON | null = event.newSubscription ? event.newSubscription.toJSON() : null;
  if (!sub) {
    const keyRes = await deps.get('/api/v1/push/key');
    if (!keyRes || !keyRes.ok) return false;
    const { key } = (await keyRes.json()) as { key: string };
    sub = await deps.subscribe(key);
  }
  if (!sub) return false;
  const res = await deps.post('/api/v1/push/subs', { ...sub, replaces: event.oldSubscription?.endpoint ?? null });
  return !!res && res.ok;
}
