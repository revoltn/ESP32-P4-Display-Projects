// Hub calls for phone notifications (hub/blink_hub/api_push.py), typed by the contract.

import type { components } from './generated/web-api';
import { request } from './client';

type S = components['schemas'];
export type PushKey = S['PushKey'];
export type PushDevice = S['PushDevice'];
export type PushDevices = S['PushDevices'];
export type PushTestResult = S['PushTestResult'];
export type NotificationPrefs = S['Prefs'];
export type KindPrefs = S['KindPrefs'];
export type QuietHours = S['QuietHours'];
export type PushLog = S['PushLog'];

export const pushApi = {
  async key(): Promise<PushKey> {
    return (await request('get', '/api/v1/push/key')).data;
  },
  /** Give the hub this device's subscription (or refresh it). */
  async subscribe(sub: PushSubscriptionJSON, label?: string): Promise<PushDevice> {
    const body = { endpoint: sub.endpoint ?? '', keys: { p256dh: sub.keys?.p256dh ?? '', auth: sub.keys?.auth ?? '' }, ...(label ? { label } : {}) };
    return (await request('post', '/api/v1/push/subs', { body })).data;
  },
  async devices(): Promise<PushDevices> {
    return (await request('get', '/api/v1/push/subs')).data;
  },
  async patchDevice(id: number, patch: { label?: string; muted?: boolean }): Promise<PushDevice> {
    return (await request('patch', '/api/v1/push/subs/{sub_id}', { path: { sub_id: id }, body: patch })).data;
  },
  async removeDevice(id: number): Promise<void> {
    await request('delete', '/api/v1/push/subs/{sub_id}', { path: { sub_id: id } });
  },
  async test(): Promise<PushTestResult> {
    return (await request('post', '/api/v1/push/test')).data;
  },
  async prefs(): Promise<NotificationPrefs> {
    return (await request('get', '/api/v1/me/prefs')).data;
  },
  async savePrefs(prefs: NotificationPrefs): Promise<NotificationPrefs> {
    return (await request('put', '/api/v1/me/prefs', { body: prefs })).data;
  },
};

/** The hub's key as the bytes PushManager.subscribe() wants. */
export function keyBytes(key: string): Uint8Array<ArrayBuffer> {
  const b64 = key.replace(/-/g, '+').replace(/_/g, '/') + '='.repeat((4 - (key.length % 4)) % 4);
  const raw = atob(b64);
  const out = new Uint8Array(new ArrayBuffer(raw.length));
  for (let i = 0; i < raw.length; i += 1) out[i] = raw.charCodeAt(i);
  return out;
}

/** Was this subscription made with the hub's current key? (A new key pair means every device subscribes again.) */
export function sameKey(current: ArrayBuffer | null | undefined, key: string): boolean {
  if (!current) return false;
  const a = new Uint8Array(current);
  const b = keyBytes(key);
  return a.length === b.length && a.every((v, i) => v === b[i]);
}
