// Cache-then-network reads for the views the family uses offline (Home, Timeline, recent events, an event).
//
// The hub is always asked first. Its answer is shown and kept on this device; when the hub cannot be reached
// (no network, or the proxy says the hub is down: 502, 503, 504), the kept answer is shown instead and the page
// is marked "offline, as of HH:MM". A sign-in that ran out (the proxy redirects, or the hub says 401) is never
// "offline" and never answered from the copy: the page says "Sign in again", and this device forgets what it
// kept (store.ts) except the actions waiting to be sent.

import { ApiError } from '../../api/client';
import { clearAll, recall, remember } from './store';
import { offlineStatus } from './status';

export function isAbort(err: unknown): boolean {
  return err instanceof DOMException && err.name === 'AbortError';
}

/** The hub (or the network to it) is not there: worth answering from the kept copy. */
export function isUnreachable(err: unknown): boolean {
  return err instanceof ApiError && (err.status === 0 || err.status === 502 || err.status === 503 || err.status === 504);
}

/** The proxy wants a new sign-in. */
export function isSignIn(err: unknown): boolean {
  return err instanceof ApiError && (err.status === 401 || err.code === 'signin_required');
}

let signedOutHandled = false;

/** The session ended: say so, and forget what was kept for it (once per page load). */
export async function signedOut(): Promise<void> {
  offlineStatus.signInNeeded();
  if (signedOutHandled) return;
  signedOutHandled = true;
  await clearAll({ outbox: false });
}

/** Tests. */
export function resetReadsForTests(): void {
  signedOutHandled = false;
}

export interface ReadOptions<T> {
  /** Keep only the newest `max` records whose key starts with `prefix`. */
  group?: { prefix: string; max: number };
  /** Runs on a fresh answer before it is kept (the session read uses it to check whose data this is). */
  fresh?: (data: T) => Promise<unknown>;
}

export async function cachedRead<T>(key: string, fetcher: () => Promise<T>, options: ReadOptions<T> = {}): Promise<T> {
  try {
    const data = await fetcher();
    offlineStatus.online();
    signedOutHandled = false;
    if (options.fresh) await options.fresh(data);
    await remember(key, data, options.group);
    return data;
  } catch (err) {
    if (isAbort(err)) throw err;
    if (isSignIn(err)) {
      await signedOut();
      throw err;
    }
    if (!isUnreachable(err)) throw err;
    const kept = await recall<T>(key);
    if (!kept) {
      offlineStatus.unreachable();
      throw err;
    }
    offlineStatus.servedFromCache(kept.savedAt);
    return kept.data;
  }
}
