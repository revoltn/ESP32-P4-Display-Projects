// The pictures kept for offline use: event thumbnails, camera stills (Home) and stills, in Cache Storage, with an
// index (size, last use) so the total stays under a cap and the least recently used go first. Used by the service
// worker (sw/sw.ts); written against two small interfaces so tests can run it with in-memory fakes.

export const THUMB_CAP_BYTES = 30 * 1024 * 1024;

/** Same-origin GETs whose answer is a picture the offline views show. */
const PICTURE_PATHS = [/^\/api\/v1\/events\/[^/]+\/thumb$/, /^\/api\/v1\/cameras\/[^/]+\/still$/, /^\/api\/v1\/stills\/[^/]+$/];

export function isPictureUrl(url: URL, origin: string): boolean {
  return url.origin === origin && PICTURE_PATHS.some((re) => re.test(url.pathname));
}

export interface ThumbEntry {
  url: string;
  size: number;
  usedAt: number;
}

/** Cache Storage, as much of it as is needed. */
export interface PictureCache {
  match(url: string): Promise<Response | undefined>;
  put(url: string, response: Response): Promise<void>;
  delete(url: string): Promise<boolean>;
}

/** The index (IndexedDB store "thumbs" in the worker). */
export interface ThumbIndex {
  get(url: string): Promise<ThumbEntry | undefined>;
  put(entry: ThumbEntry): Promise<unknown>;
  delete(url: string): Promise<unknown>;
  all(): Promise<ThumbEntry[]>;
}

/** Only a plain same-origin 200 picture is kept: never a redirect (a sign-in page) or an error. */
export function keepable(res: Response): boolean {
  if (res.status !== 200 || res.redirected) return false;
  if (res.type !== 'basic' && res.type !== 'default') return false;
  return (res.headers.get('content-type') ?? '').startsWith('image/');
}

export class ThumbStore {
  constructor(
    private readonly cache: PictureCache,
    private readonly index: ThumbIndex,
    private readonly cap = THUMB_CAP_BYTES,
    private readonly now: () => number = Date.now,
  ) {}

  /** Keep a copy of a fresh answer (pass a clone; the original goes to the page). */
  async remember(url: string, res: Response): Promise<void> {
    if (!keepable(res)) return;
    const body = await res.blob();
    if (body.size > this.cap / 4) return; // one picture never takes most of the room
    const headers = new Headers({ 'Content-Type': res.headers.get('content-type') ?? 'image/webp', 'X-Kept-At': String(this.now()) });
    await this.cache.put(url, new Response(body, { status: 200, headers }));
    await this.index.put({ url, size: body.size, usedAt: this.now() });
    await this.evict();
  }

  /** The kept copy, or undefined; marks it used. */
  async lookup(url: string): Promise<Response | undefined> {
    const hit = await this.cache.match(url);
    if (!hit) return undefined;
    const entry = await this.index.get(url);
    if (entry) await this.index.put({ ...entry, usedAt: this.now() });
    return hit;
  }

  async total(): Promise<number> {
    return (await this.index.all()).reduce((sum, e) => sum + e.size, 0);
  }

  /** Remove the least recently used until the total is under the cap. Returns how many were removed. */
  async evict(): Promise<number> {
    const entries = await this.index.all();
    let total = entries.reduce((sum, e) => sum + e.size, 0);
    if (total <= this.cap) return 0;
    entries.sort((a, b) => a.usedAt - b.usedAt);
    let removed = 0;
    for (const e of entries) {
      if (total <= this.cap) break;
      await this.cache.delete(e.url);
      await this.index.delete(e.url);
      total -= e.size;
      removed += 1;
    }
    return removed;
  }
}
