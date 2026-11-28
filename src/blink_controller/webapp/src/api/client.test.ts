import { afterEach, describe, expect, it, vi } from 'vitest';
import { ApiError, buildUrl, request, setFetch } from './client';
import { api, describeError } from './endpoints';

function json(status: number, body: unknown, headers: Record<string, string> = {}): Response {
  return new Response(body === undefined ? null : JSON.stringify(body), { status, headers: { 'Content-Type': 'application/json', ...headers } });
}

afterEach(() => setFetch((input, init) => fetch(input, init)));

describe('addresses', () => {
  it('fills path parameters and repeats array query parameters', () => {
    expect(buildUrl('/api/v1/events/{event_id}', { event_id: 'a b/c' })).toBe('/api/v1/events/a%20b%2Fc');
    expect(buildUrl('/api/v1/events', undefined, { camera: ['front', 'side'], reviewed: false, cursor: null, from: '' })).toBe(
      '/api/v1/events?camera=front&camera=side&reviewed=false',
    );
  });

  it('builds still addresses that change when the still changes', () => {
    expect(api.cameraStillUrl('front', { w: 640, h: 360, fit: 'cover', fmt: 'webp', v: 'abc' })).toBe(
      '/api/v1/cameras/front/still?w=640&h=360&fit=cover&fmt=webp&v=abc',
    );
  });
});

describe('requests', () => {
  it('sends JSON and reads JSON', async () => {
    const calls: [string, RequestInit | undefined][] = [];
    setFetch(async (input, init) => {
      calls.push([input, init]);
      return json(200, { id: 'e1', reviewed: true });
    });
    const res = await api.patchEvent('e1', { reviewed: true });
    expect(res).toEqual({ id: 'e1', reviewed: true });
    expect(calls[0]![0]).toBe('/api/v1/events/e1');
    expect(calls[0]![1]!.method).toBe('PATCH');
    expect(calls[0]![1]!.body).toBe('{"reviewed":true}');
  });

  it("turns the hub's error shape into an ApiError", async () => {
    setFetch(async () => json(412, { error: 'etag_mismatch', detail: 'the configuration changed; fetch it again', etag: 'new' }, { ETag: '"new"' }));
    const err = await api.patchConfig({}, 'old').catch((e: unknown) => e);
    expect(err).toBeInstanceOf(ApiError);
    expect(err).toMatchObject({ status: 412, code: 'etag_mismatch' });
    expect((err as ApiError).body?.etag).toBe('new');
    expect(describeError(err)).toBe('Someone else saved a change first.');
  });

  it("reads FastAPI's own error shape too", async () => {
    setFetch(async () => json(422, { detail: [{ loc: ['body', 'id'], msg: 'String should match pattern' }] }));
    const err = (await api.addDevice('bad id', null).catch((e: unknown) => e)) as ApiError;
    expect(err.code).toBe('http_422');
    expect(err.detail).toBe('String should match pattern');
  });

  it('reports no answer as a network error', async () => {
    setFetch(async () => {
      throw new TypeError('Failed to fetch');
    });
    const err = (await request('get', '/api/v1/me').catch((e: unknown) => e)) as ApiError;
    expect(err).toMatchObject({ status: 0, code: 'network' });
    expect(describeError(err)).toMatch(/cannot be reached/);
  });

  it('sends If-Match with the quoted ETag', async () => {
    const seen = vi.fn();
    setFetch(async (_input, init) => {
      seen((init!.headers as Record<string, string>)['If-Match']);
      return json(200, { etag: 'n', version: 2, config: {}, rejection: null });
    });
    await api.patchConfig({ system: { push_events: true } }, 'abc123');
    expect(seen).toHaveBeenCalledWith('"abc123"');
  });
});

describe('snapshots and Blink sign-in while Blink is not set up', () => {
  it('maps 503 to a calm "unavailable"', async () => {
    setFetch(async () => json(503, { error: 'blink_not_configured', detail: 'this hub has no Blink client installed', blink: 'not_configured' }));
    expect(await api.refreshStill('front')).toEqual({ kind: 'unavailable', blink: 'not_configured', detail: 'this hub has no Blink client installed' });
    expect(await api.blinkLoginStart()).toMatchObject({ kind: 'unavailable', reason: 'blink_not_configured', blink: 'not_configured' });
    expect(await api.blinkLoginComplete('https://example.invalid/cb')).toMatchObject({ kind: 'unavailable', reason: 'blink_not_configured' });
  });

  it('reads the cached answer', async () => {
    setFetch(async () => json(200, { status: 'cached', retry_after_s: 42 }));
    expect(await api.refreshStill('front')).toEqual({ kind: 'cached', retryAfterS: 42 });
    setFetch(async () => json(202, { status: 'requested' }));
    expect(await api.refreshStill('front')).toEqual({ kind: 'requested' });
  });
});
