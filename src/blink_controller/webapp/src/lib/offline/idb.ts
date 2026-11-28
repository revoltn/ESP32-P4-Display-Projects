// A very small IndexedDB wrapper: one database, promise-returning get/put/delete/all/clear. No library.
// Used by the page (cache of what the hub last said, the outbox) and by the service worker (thumbnail index,
// notification history), so it touches nothing but `indexedDB` (present in both).

export const DB_NAME = 'blink-offline';
export const DB_VERSION = 1;

/** Object stores. Keys: views by name ("cameras", "event:<id>", ...), the rest as noted. */
export const STORES = {
  /** What the hub last answered for a read: { key, data, savedAt, user }. */
  views: 'views',
  /** Actions taken offline, replayed in order: auto-increment id. */
  outbox: 'outbox',
  /** Thumbnails the service worker keeps (the pictures are in Cache Storage): { url, size, usedAt }. */
  thumbs: 'thumbs',
  /** The last notifications this device received: auto-increment id. */
  notes: 'notes',
  /** Small facts: { key, value } (who the cached data belongs to). */
  meta: 'meta',
} as const;

export type StoreName = (typeof STORES)[keyof typeof STORES];

function factory(): IDBFactory | null {
  try {
    return typeof indexedDB === 'undefined' ? null : indexedDB;
  } catch {
    return null; // some browsers throw in private windows
  }
}

/** False where there is no IndexedDB (old browsers, some private windows, jsdom without a fake): everything then no-ops. */
export function available(): boolean {
  return factory() !== null;
}

function done<T>(req: IDBRequest<T>): Promise<T> {
  return new Promise((resolve, reject) => {
    req.onsuccess = () => resolve(req.result);
    req.onerror = () => reject(req.error ?? new Error('IndexedDB request failed'));
  });
}

let opening: Promise<IDBDatabase> | null = null;

export function openDb(): Promise<IDBDatabase> {
  const idb = factory();
  if (!idb) return Promise.reject(new Error('IndexedDB is not available'));
  if (!opening) {
    opening = new Promise<IDBDatabase>((resolve, reject) => {
      const req = idb.open(DB_NAME, DB_VERSION);
      req.onupgradeneeded = () => {
        const db = req.result;
        if (!db.objectStoreNames.contains(STORES.views)) db.createObjectStore(STORES.views, { keyPath: 'key' });
        if (!db.objectStoreNames.contains(STORES.outbox)) db.createObjectStore(STORES.outbox, { keyPath: 'id', autoIncrement: true });
        if (!db.objectStoreNames.contains(STORES.thumbs)) db.createObjectStore(STORES.thumbs, { keyPath: 'url' });
        if (!db.objectStoreNames.contains(STORES.notes)) db.createObjectStore(STORES.notes, { keyPath: 'id', autoIncrement: true });
        if (!db.objectStoreNames.contains(STORES.meta)) db.createObjectStore(STORES.meta, { keyPath: 'key' });
      };
      req.onsuccess = () => {
        const db = req.result;
        // Another tab (or the worker) upgrading later: let it, and open again next time.
        db.onversionchange = () => {
          db.close();
          opening = null;
        };
        resolve(db);
      };
      req.onerror = () => {
        opening = null;
        reject(req.error ?? new Error('IndexedDB open failed'));
      };
      req.onblocked = () => undefined;
    });
  }
  return opening;
}

/** Tests: forget the open connection (after deleting the database). */
export async function closeDb(): Promise<void> {
  if (!opening) return;
  try {
    (await opening).close();
  } catch {
    // never opened
  }
  opening = null;
}

async function tx<T>(store: StoreName, mode: IDBTransactionMode, work: (s: IDBObjectStore) => IDBRequest<T>): Promise<T> {
  const db = await openDb();
  return new Promise<T>((resolve, reject) => {
    const t = db.transaction(store, mode);
    const req = work(t.objectStore(store));
    let result: T;
    req.onsuccess = () => {
      result = req.result;
    };
    t.oncomplete = () => resolve(result);
    t.onerror = () => reject(t.error ?? req.error ?? new Error('IndexedDB transaction failed'));
    t.onabort = () => reject(t.error ?? new Error('IndexedDB transaction aborted'));
  });
}

export function get<T>(store: StoreName, key: IDBValidKey): Promise<T | undefined> {
  return tx<T | undefined>(store, 'readonly', (s) => s.get(key) as IDBRequest<T | undefined>);
}

export function put<T>(store: StoreName, value: T): Promise<IDBValidKey> {
  return tx(store, 'readwrite', (s) => s.put(value));
}

export function del(store: StoreName, key: IDBValidKey): Promise<undefined> {
  return tx(store, 'readwrite', (s) => s.delete(key));
}

/** Every record, in key order. */
export function all<T>(store: StoreName): Promise<T[]> {
  return tx<T[]>(store, 'readonly', (s) => s.getAll() as IDBRequest<T[]>);
}

export function count(store: StoreName): Promise<number> {
  return tx(store, 'readonly', (s) => s.count());
}

export function clear(store: StoreName): Promise<undefined> {
  return tx(store, 'readwrite', (s) => s.clear());
}

export { done as requestDone };
