// The page's copy of what the hub last said, per signed-in user, and the switch that clears it all.
//
// Every record is stamped with the user it was received for; a different user signing in (or a sign-out:
// the proxy asking for a new sign-in) clears everything this device kept: reads, thumbnails, the
// notification history and the outbox (the outbox only when another user signs in; for the same person it
// waits for the sign-in and is then sent).

import { all, available, clear, del, get, put, STORES } from './idb';
import { offlineStatus } from './status';

export interface ViewRecord<T = unknown> {
  key: string;
  data: T;
  /** Epoch ms when the hub answered. */
  savedAt: number;
  user: string;
}

/** Cache Storage names the service worker uses for thumbnails (sw/sw.ts); cleared with everything else. */
export const THUMB_CACHE = 'blink-thumbs-v1';

const OWNER_KEY = 'owner';
let owner: string | null = null;
let ownerLoaded: Promise<string | null> | null = null;

async function loadOwner(): Promise<string | null> {
  if (!available()) return null;
  if (!ownerLoaded) {
    ownerLoaded = get<{ key: string; value: string }>(STORES.meta, OWNER_KEY).then(
      (row) => {
        owner = row?.value ?? null;
        return owner;
      },
      () => null,
    );
  }
  return ownerLoaded;
}

/** Who the kept data belongs to (null = nobody yet, or no IndexedDB). */
export async function currentOwner(): Promise<string | null> {
  return owner ?? (await loadOwner());
}

/**
 * The hub said who is signed in. Another user than the one the kept data belongs to: clear everything first.
 * Returns true when it cleared.
 */
export async function ensureOwner(user: string): Promise<boolean> {
  if (!available()) return false;
  const was = await currentOwner();
  if (was === user) return false;
  if (was !== null) await clearAll({ outbox: true });
  owner = user;
  ownerLoaded = Promise.resolve(user);
  try {
    await put(STORES.meta, { key: OWNER_KEY, value: user });
  } catch {
    // storage full or blocked: the data is not kept, which is safe
  }
  return was !== null;
}

/** Remember one read for the current owner. Groups ("event:", "events:") keep only their newest `max` records. */
export async function remember<T>(key: string, data: T, group?: { prefix: string; max: number }): Promise<void> {
  const user = await currentOwner();
  if (!available() || user === null) return;
  try {
    await put<ViewRecord<T>>(STORES.views, { key, data, savedAt: Date.now(), user });
    if (group) await trimGroup(group.prefix, group.max);
  } catch {
    // quota: reading from the hub still works; only the offline copy is missing
  }
}

async function trimGroup(prefix: string, max: number): Promise<void> {
  const rows = (await all<ViewRecord>(STORES.views)).filter((r) => r.key.startsWith(prefix));
  if (rows.length <= max) return;
  rows.sort((a, b) => a.savedAt - b.savedAt);
  for (const r of rows.slice(0, rows.length - max)) await del(STORES.views, r.key);
}

/** The kept copy of a read, only if it belongs to the current owner. */
export async function recall<T>(key: string): Promise<ViewRecord<T> | null> {
  const user = await currentOwner();
  if (!available() || user === null) return null;
  try {
    const row = await get<ViewRecord<T>>(STORES.views, key);
    return row && row.user === user ? row : null;
  } catch {
    return null;
  }
}

async function clearCaches(): Promise<void> {
  try {
    if (typeof caches !== 'undefined') await caches.delete(THUMB_CACHE);
  } catch {
    // no Cache Storage here
  }
}

/** Forget everything this device kept. `outbox: false` keeps actions waiting for the same person's next sign-in. */
export async function clearAll(options: { outbox: boolean } = { outbox: true }): Promise<void> {
  await clearCaches();
  if (!available()) return;
  const stores = [STORES.views, STORES.thumbs, STORES.notes, ...(options.outbox ? [STORES.outbox] : [])];
  for (const s of stores) {
    try {
      await clear(s);
    } catch {
      // nothing to clear
    }
  }
  if (options.outbox) {
    try {
      await del(STORES.meta, OWNER_KEY);
    } catch {
      // nothing kept
    }
    owner = null;
    ownerLoaded = Promise.resolve(null);
    offlineStatus.setWaiting(0);
  }
  // The service worker keeps its own handle on the thumbnail cache; tell it too (it may hold an index in memory).
  try {
    navigator.serviceWorker?.controller?.postMessage({ t: 'cleared' });
  } catch {
    // no worker
  }
}

/** Tests: forget the in-memory owner (after the database was deleted). */
export function resetOwnerForTests(): void {
  owner = null;
  ownerLoaded = null;
}
