// The offline data layer against a real IndexedDB implementation (fake-indexeddb): cache-then-network reads,
// sign-in handling, clearing, the outbox's order and replay, the picture cache's eviction, the notification list.

import 'fake-indexeddb/auto';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { ApiError, request, setFetch } from '../../api/client';
import { api } from '../../api/endpoints';
import { event as eventFixture } from '../../test/fixtures';
import { markAllReviewed, replayOutbox, setReviewed, snoozeFor } from './actions';
import { all, closeDb, DB_NAME, put, STORES } from './idb';
import { addNote, listNotes } from './notes';
import { enqueue, pending, replay, type OutboxAction } from './outbox';
import { cachedRead, resetReadsForTests } from './reads';
import { offlineStatus } from './status';
import { clearAll, currentOwner, ensureOwner, recall, remember, resetOwnerForTests } from './store';
import { keepable, ThumbStore, type PictureCache, type ThumbEntry, type ThumbIndex } from './thumbs';

async function wipe(): Promise<void> {
  await closeDb();
  await new Promise<void>((resolve) => {
    const req = indexedDB.deleteDatabase(DB_NAME);
    req.onsuccess = req.onerror = req.onblocked = () => resolve();
  });
  resetOwnerForTests();
  resetReadsForTests();
  offlineStatus.reset();
}

beforeEach(wipe);
afterEach(wipe);

const net = () => new ApiError(0, 'network', 'The hub cannot be reached.');
const http = (status: number, code = `http_${status}`) => new ApiError(status, code, code);

describe('cache-then-network reads', () => {
  it('asks the hub first, keeps the answer, and shows the kept copy (marked "as of") when the hub is out of reach', async () => {
    await ensureOwner('kim');
    vi.spyOn(Date, 'now').mockReturnValue(1_000_000);
    expect(await cachedRead('cameras', async () => ({ n: 1 }))).toEqual({ n: 1 });
    expect(offlineStatus.get().offline).toBe(false);
    vi.spyOn(Date, 'now').mockReturnValue(2_000_000);
    expect(await cachedRead('cameras', () => Promise.reject(net()))).toEqual({ n: 1 });
    expect(offlineStatus.get()).toMatchObject({ offline: true, asOf: 1_000_000, signIn: false });
    // The proxy says the hub is down: the same.
    for (const status of [502, 503, 504]) expect(await cachedRead('cameras', () => Promise.reject(http(status)))).toEqual({ n: 1 });
    // Back online: fresh again, and the banner goes.
    expect(await cachedRead('cameras', async () => ({ n: 2 }))).toEqual({ n: 2 });
    expect(offlineStatus.get()).toMatchObject({ offline: false, asOf: null });
  });

  it('never answers an error that is the hub speaking (404, 500) from the copy', async () => {
    await ensureOwner('kim');
    await cachedRead('event:e1', async () => ({ id: 'e1' }));
    await expect(cachedRead('event:e1', () => Promise.reject(http(404, 'no_event')))).rejects.toMatchObject({ status: 404 });
    await expect(cachedRead('event:e1', () => Promise.reject(http(500)))).rejects.toMatchObject({ status: 500 });
    expect(offlineStatus.get().offline).toBe(false);
  });

  it('with nothing kept, says offline and passes the error on', async () => {
    await ensureOwner('kim');
    await expect(cachedRead('timeline', () => Promise.reject(net()))).rejects.toMatchObject({ status: 0 });
    expect(offlineStatus.get()).toMatchObject({ offline: true, asOf: null });
  });

  it('keeps only the newest records of a group', async () => {
    await ensureOwner('kim');
    let t = 0;
    vi.spyOn(Date, 'now').mockImplementation(() => (t += 10));
    for (let i = 0; i < 5; i += 1) await remember(`event:${i}`, { i }, { prefix: 'event:', max: 3 });
    const keys = (await all<{ key: string }>(STORES.views)).map((r) => r.key).sort();
    expect(keys).toEqual(['event:2', 'event:3', 'event:4']);
  });

  it('the app reads go through it: me, cameras, events (first page), an event, the timeline range', async () => {
    const calls: string[] = [];
    let up = true;
    setFetch(async (input) => {
      calls.push(input);
      if (!up) throw new TypeError('Failed to fetch');
      const path = new URL(input, 'http://hub.test').pathname;
      const body = path === '/api/v1/me' ? { user: 'kim' } : { path };
      return new Response(JSON.stringify(body), { status: 200, headers: { 'Content-Type': 'application/json' } });
    });
    await api.me();
    expect(await currentOwner()).toBe('kim');
    await api.cameras();
    await api.events({ kind: 'camera', limit: 50 });
    await api.event('e1');
    await api.timeline({ from: '1', to: '2' });
    up = false;
    expect(await api.me()).toEqual({ user: 'kim' });
    expect(await api.cameras()).toEqual({ path: '/api/v1/cameras' });
    expect(await api.events({ kind: 'camera', limit: 50 })).toEqual({ path: '/api/v1/events' });
    expect(await api.event('e1')).toEqual({ path: '/api/v1/events/e1' });
    // The last viewed range is shown whatever range is asked for now ...
    expect(await api.timeline({ from: '5', to: '6' })).toEqual({ path: '/api/v1/timeline' });
    // ... but a step to the next event, or a later page of the list, is never answered from the copy.
    await expect(api.timeline({ from: '5', to: '6', order: 'asc', limit: 200 })).rejects.toMatchObject({ status: 0 });
    await expect(api.events({ kind: 'camera', limit: 50, cursor: 'x' })).rejects.toMatchObject({ status: 0 });
    expect(offlineStatus.get().offline).toBe(true);
  });
});

describe('a sign-in that ran out', () => {
  it('is a 302 from the proxy or its HTML page, never "offline", and is never served from the copy', async () => {
    setFetch(async () => new Response(null, { status: 302, headers: { Location: 'https://login.example.test/' } }));
    await expect(request('get', '/api/v1/cameras')).rejects.toMatchObject({ status: 401, code: 'signin_required' });
    setFetch(async () => new Response('<html>Sign in</html>', { status: 200, headers: { 'Content-Type': 'text/html; charset=utf-8' } }));
    await expect(request('get', '/api/v1/cameras')).rejects.toMatchObject({ status: 401, code: 'signin_required' });
  });

  it('clears what was kept (but keeps the outbox for the same person) and says "sign in again"', async () => {
    await ensureOwner('kim');
    await cachedRead('cameras', async () => ({ n: 1 }));
    await enqueue({ kind: 'review', event: 'e1', reviewed: true }, 'Mark reviewed');
    await addNote({ at: 1, kind: 'alert', title: 'Person', body: '', url: '/events/e1' });
    await expect(cachedRead('cameras', () => Promise.reject(new ApiError(401, 'signin_required', 'x')))).rejects.toMatchObject({ status: 401 });
    expect(offlineStatus.get()).toMatchObject({ signIn: true, offline: false });
    expect(await recall('cameras')).toBeNull();
    expect(await listNotes()).toEqual([]);
    expect((await pending()).map((p) => p.label)).toEqual(['Mark reviewed']);
    expect(await currentOwner()).toBe('kim');
  });

  it('a different person signing in clears everything, the outbox too', async () => {
    await ensureOwner('kim');
    await cachedRead('cameras', async () => ({ n: 1 }));
    await enqueue({ kind: 'mark_all', before: 1 }, 'Mark all reviewed');
    expect(await ensureOwner('kim')).toBe(false);
    expect(await ensureOwner('sam')).toBe(true);
    expect(await recall('cameras')).toBeNull();
    expect(await pending()).toEqual([]);
    expect(offlineStatus.get().waiting).toBe(0);
  });

  it('clearAll empties the picture cache too', async () => {
    const deleted: string[] = [];
    vi.stubGlobal('caches', { delete: async (name: string) => (deleted.push(name), true) });
    await ensureOwner('kim');
    await put(STORES.thumbs, { url: '/x', size: 1, usedAt: 1 });
    await clearAll();
    expect(deleted).toEqual(['blink-thumbs-v1']);
    expect(await all(STORES.thumbs)).toEqual([]);
    expect(await currentOwner()).toBeNull();
    vi.unstubAllGlobals();
  });
});

describe('the outbox', () => {
  const ok = () => Promise.resolve();

  it('replays in the order the actions were taken and empties itself', async () => {
    await ensureOwner('kim');
    await enqueue({ kind: 'review', event: 'e1', reviewed: true }, 'one');
    await enqueue({ kind: 'snooze', scope: 'camera:front', until: Date.now() / 1000 + 3600 }, 'two');
    await enqueue({ kind: 'review', event: 'e1', reviewed: false }, 'three');
    expect(offlineStatus.get().waiting).toBe(3);
    const sent: OutboxAction[] = [];
    const r = await replay(async (a) => void sent.push(a));
    expect(r).toEqual({ sent: 3, dropped: 0, stopped: null });
    expect(sent.map((a) => a.kind)).toEqual(['review', 'snooze', 'review']);
    expect((sent[2] as { reviewed: boolean }).reviewed).toBe(false);
    expect(await pending()).toEqual([]);
    expect(offlineStatus.get().waiting).toBe(0);
  });

  it('stops at the first action the hub cannot take yet and resumes from it later', async () => {
    await ensureOwner('kim');
    for (const e of ['a', 'b', 'c']) await enqueue({ kind: 'review', event: e, reviewed: true }, e);
    let calls = 0;
    const r = await replay(async () => {
      calls += 1;
      if (calls === 2) throw new ApiError(0, 'network', 'x');
    });
    expect(r).toEqual({ sent: 1, dropped: 0, stopped: 'unreachable' });
    expect((await pending()).map((p) => p.label)).toEqual(['b', 'c']);
    const later: string[] = [];
    await replay(async (a) => void later.push((a as { event: string }).event));
    expect(later).toEqual(['b', 'c']);
  });

  it('a 5xx or 429 keeps the action; a 4xx drops it and tells the person; later actions still go', async () => {
    await ensureOwner('kim');
    await enqueue({ kind: 'review', event: 'gone', reviewed: true }, 'Mark reviewed');
    await enqueue({ kind: 'review', event: 'ok', reviewed: true }, 'Mark reviewed');
    const r = await replay(async (a) => {
      if ((a as { event: string }).event === 'gone') throw new ApiError(404, 'no_event', 'unknown event');
    });
    expect(r).toEqual({ sent: 1, dropped: 1, stopped: null });
    expect(offlineStatus.get().notices.map((n) => n.text)).toEqual(['“Mark reviewed” was not sent: it no longer exists on the hub.']);
    await enqueue({ kind: 'review', event: 'x', reviewed: true }, 'x');
    expect((await replay(() => Promise.reject(new ApiError(503, 'http_503', 'x')))).stopped).toBe('unreachable');
    expect((await replay(() => Promise.reject(new ApiError(429, 'rate', 'x')))).stopped).toBe('unreachable');
    expect(await pending()).toHaveLength(1);
  });

  it('a snooze that would already have ended is not sent', async () => {
    await ensureOwner('kim');
    await enqueue({ kind: 'snooze', scope: 'all', until: Date.now() / 1000 - 1 }, 'Snooze alerts for 1 hour');
    const send = vi.fn(ok);
    expect(await replay(send)).toEqual({ sent: 0, dropped: 1, stopped: null });
    expect(send).not.toHaveBeenCalled();
    expect(offlineStatus.get().notices[0]?.text).toMatch(/would already have ended/);
  });

  it('a sign-in that ran out stops replay and keeps the actions', async () => {
    await ensureOwner('kim');
    await enqueue({ kind: 'review', event: 'e', reviewed: true }, 'e');
    expect((await replay(() => Promise.reject(new ApiError(401, 'signin_required', 'x')))).stopped).toBe('signin');
    expect(offlineStatus.get().signIn).toBe(true);
    expect(await pending()).toHaveLength(1);
  });

  it('never sends an action as somebody else', async () => {
    await ensureOwner('kim');
    await put(STORES.outbox, { user: 'sam', at: 1, label: 'theirs', action: { kind: 'review', event: 'e', reviewed: true } });
    const send = vi.fn(ok);
    expect(await replay(send)).toEqual({ sent: 0, dropped: 1, stopped: null });
    expect(send).not.toHaveBeenCalled();
  });

  it('writes go to the outbox only when the hub cannot be reached, and say how they will look', async () => {
    await ensureOwner('kim');
    const bodies: unknown[] = [];
    let up = false;
    setFetch(async (input, init) => {
      if (!up) throw new TypeError('Failed to fetch');
      bodies.push({ url: new URL(input, 'http://hub.test').pathname, body: init?.body ? JSON.parse(String(init.body)) : null });
      return new Response('{}', { status: 200, headers: { 'Content-Type': 'application/json' } });
    });
    const ev = eventFixture({ id: 'e9', reviewed_by: ['sam'] });
    const marked = await setReviewed(ev, true, 'kim');
    expect(marked.queued).toBe(true);
    expect(marked.event.reviewed_by).toEqual(['sam', 'kim']);
    expect((await markAllReviewed()).queued).toBe(true);
    vi.spyOn(Date, 'now').mockReturnValue(1_700_000_000_000);
    expect((await snoozeFor('camera:front', 60, 'Snooze Front for 1 hour')).queued).toBe(true);
    vi.restoreAllMocks();
    expect(offlineStatus.get().waiting).toBe(3);
    up = true;
    // The snooze kept its end time from when it was pressed; long past now, so it is dropped, not sent late.
    const r = await replayOutbox();
    expect(r).toMatchObject({ sent: 2, dropped: 1 });
    expect(bodies).toEqual([
      { url: '/api/v1/events/e9', body: { reviewed: true } },
      { url: '/api/v1/events/mark-all-reviewed', body: { before: expect.any(Number) } },
    ]);
  });
});

describe('the picture cache', () => {
  function fakes() {
    const files = new Map<string, Response>();
    const entries = new Map<string, ThumbEntry>();
    const cache: PictureCache = {
      match: async (u) => files.get(u)?.clone(),
      put: async (u, r) => void files.set(u, r),
      delete: async (u) => files.delete(u),
    };
    const index: ThumbIndex = {
      get: async (u) => entries.get(u),
      put: async (e) => entries.set(e.url, e),
      delete: async (u) => entries.delete(u),
      all: async () => [...entries.values()],
    };
    return { files, entries, cache, index };
  }
  const pic = (bytes: number, init: ResponseInit = {}) =>
    new Response(new Uint8Array(bytes), { status: 200, headers: { 'Content-Type': 'image/webp' }, ...init });

  it('keeps pictures and drops the least recently used beyond the cap', async () => {
    const f = fakes();
    let now = 0;
    const store = new ThumbStore(f.cache, f.index, 1000, () => (now += 1));
    await store.remember('/a', pic(240));
    await store.remember('/b', pic(240));
    await store.remember('/c', pic(240));
    expect(await store.lookup('/a')).toBeDefined(); // /a is used again: /b is now the oldest
    await store.remember('/d', pic(240));
    await store.remember('/e', pic(240));
    expect([...f.files.keys()].sort()).toEqual(['/a', '/c', '/d', '/e']);
    expect(await store.total()).toBeLessThanOrEqual(1000);
    await store.remember('/huge', pic(400)); // more than a quarter of the room: not kept at all
    expect(f.files.has('/huge')).toBe(false);
  });

  it('never keeps a redirect, an error or something that is not a picture', () => {
    expect(keepable(pic(10))).toBe(true);
    expect(keepable(new Response('x', { status: 404, headers: { 'Content-Type': 'image/webp' } }))).toBe(false);
    expect(keepable(new Response('<html>', { status: 200, headers: { 'Content-Type': 'text/html' } }))).toBe(false);
    const redirected = pic(10);
    Object.defineProperty(redirected, 'redirected', { value: true });
    expect(keepable(redirected)).toBe(false);
  });
});

describe('the notification list', () => {
  it('keeps the newest 50, newest first', async () => {
    for (let i = 0; i < 53; i += 1) await addNote({ at: i, kind: 'alert', title: `n${i}`, body: '', url: '/' });
    const notes = await listNotes();
    expect(notes).toHaveLength(50);
    expect(notes[0]!.title).toBe('n52');
    expect(notes[49]!.title).toBe('n3');
  });
});
