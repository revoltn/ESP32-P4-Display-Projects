import { render } from '@testing-library/react';
import { MemoryRouter } from 'react-router';
import { setFetch } from '../api/client';
import type { LiveStatus } from '../api/live';
import type { HubMessage, Me } from '../api/types';
import { AppRoutes, SessionFallback } from '../App';
import { Chime } from '../lib/chime';
import { AlertsProvider } from '../state/alerts';
import { LiveProvider } from '../state/live';
import { SessionProvider } from '../state/session';

export interface Call {
  method: string;
  url: string;
  headers: Record<string, string>;
  body: unknown;
}

type Reply = { status: number; body?: unknown; headers?: Record<string, string> } | unknown;
type Handler = (call: Call) => Reply | Promise<Reply>;

/**
 * A fake hub for component tests. Routes are "METHOD /path" (query ignored) and answer with a
 * body (200) or { status, body }. Unknown routes answer 404 like the hub.
 */
export class FakeHub {
  calls: Call[] = [];
  private routes = new Map<string, Handler>();

  on(route: string, handler: Handler): this;
  on(route: string, reply: Reply): this;
  on(route: string, handler: Handler | Reply): this {
    this.routes.set(route, typeof handler === 'function' ? (handler as Handler) : () => handler);
    return this;
  }

  install(): void {
    setFetch(async (input, init) => {
      const url = new URL(input, 'http://hub.test');
      const method = (init?.method ?? 'GET').toUpperCase();
      const headers = (init?.headers ?? {}) as Record<string, string>;
      const body = typeof init?.body === 'string' ? JSON.parse(init.body) : undefined;
      const call: Call = { method, url: url.pathname + url.search, headers, body };
      this.calls.push(call);
      const handler = this.routes.get(`${method} ${url.pathname}`);
      if (!handler) return new Response(JSON.stringify({ error: 'not_found' }), { status: 404 });
      const reply = await handler(call);
      const r = reply && typeof reply === 'object' && 'status' in reply ? (reply as { status: number; body?: unknown; headers?: Record<string, string> }) : { status: 200, body: reply };
      return new Response(r.body === undefined ? null : JSON.stringify(r.body), {
        status: r.status,
        headers: { 'Content-Type': 'application/json', ...(r.headers ?? {}) },
      });
    });
  }

  callsTo(method: string, path: string): Call[] {
    return this.calls.filter((c) => c.method === method && c.url.split('?')[0] === path);
  }
}

/** A socket the test drives: push hub messages and resyncs at will. */
export class FakeLive {
  private handlers: { onMessage: (m: HubMessage) => void; onStatus: (s: LiveStatus) => void; onResync: () => void } | null = null;
  factory = (handlers: { onMessage: (m: HubMessage) => void; onStatus: (s: LiveStatus) => void; onResync: () => void }) => {
    this.handlers = handlers;
    return {
      start: () => handlers.onStatus('open'),
      stop: () => undefined,
    };
  };
  send(msg: HubMessage): void {
    this.handlers?.onMessage(msg);
  }
  resync(): void {
    this.handlers?.onResync();
  }
  /** The socket's state, as the header shows it. */
  status(s: LiveStatus): void {
    this.handlers?.onStatus(s);
  }
}

/** Render the app at `route` against the fake hub. `me` is GET /api/v1/me: a Me, or { status, body }. */
export function renderApp(route: string, hub: FakeHub, me: Me | { status: number; body: unknown }, live = new FakeLive(), chime: Chime = new Chime(() => null)) {
  hub.on('GET /api/v1/me', me);
  hub.install();
  const utils = render(
    <MemoryRouter initialEntries={[route]}>
      <LiveProvider socketFactory={live.factory}>
        <SessionProvider fallback={(load, retry) => <SessionFallback load={load} retry={retry} />}>
          <AlertsProvider chime={chime}>
            <AppRoutes />
          </AlertsProvider>
        </SessionProvider>
      </LiveProvider>
    </MemoryRouter>,
  );
  return { ...utils, live };
}
