// The one WebSocket to the hub (WS /api/v1/ws). Messages are hints to refetch from the REST API,
// so a reconnect loses nothing: after the hub's `hello` on a new connection the app refetches what
// it shows ("resync"). Reconnects back off 1, 2, 5, 10, 30 s like the display does, with jitter.

import type { HubMessage } from './types';

export type LiveStatus = 'connecting' | 'open' | 'reconnecting' | 'stopped';

export interface SocketLike {
  onopen: ((ev: Event) => void) | null;
  onmessage: ((ev: MessageEvent) => void) | null;
  onclose: ((ev: CloseEvent) => void) | null;
  onerror: ((ev: Event) => void) | null;
  close(code?: number, reason?: string): void;
  readonly readyState: number;
}

export interface LiveOptions {
  url: string;
  onMessage: (msg: HubMessage) => void;
  onStatus?: (status: LiveStatus, detail?: { code?: number; attempt?: number; retryInMs?: number }) => void;
  /** Called after the hub's hello on every connection but the first: refetch what is shown. */
  onResync?: () => void;
  createSocket?: (url: string) => SocketLike;
  backoffMs?: number[];
  /** Close and reconnect when nothing (not even a ping) arrived for this long. The hub pings after 30 s of quiet. */
  silenceMs?: number;
  random?: () => number;
}

export const DEFAULT_BACKOFF_MS = [1000, 2000, 5000, 10000, 30000];

export function liveUrl(loc: Pick<Location, 'protocol' | 'host'> = window.location): string {
  return `${loc.protocol === 'https:' ? 'wss' : 'ws'}://${loc.host}/api/v1/ws`;
}

export function parseMessage(text: unknown): HubMessage | null {
  if (typeof text !== 'string') return null;
  try {
    const msg = JSON.parse(text) as unknown;
    if (msg && typeof msg === 'object' && typeof (msg as { t?: unknown }).t === 'string') return msg as HubMessage;
  } catch {
    // ignore: not JSON
  }
  return null;
}

export class LiveSocket {
  private readonly opts: Required<Omit<LiveOptions, 'onStatus' | 'onResync'>> & Pick<LiveOptions, 'onStatus' | 'onResync'>;
  private socket: SocketLike | null = null;
  private attempt = 0;
  private hellos = 0;
  private stopped = true;
  private retryTimer: ReturnType<typeof setTimeout> | null = null;
  private silenceTimer: ReturnType<typeof setTimeout> | null = null;

  constructor(options: LiveOptions) {
    this.opts = {
      createSocket: (url) => new WebSocket(url) as unknown as SocketLike,
      backoffMs: DEFAULT_BACKOFF_MS,
      silenceMs: 75_000,
      random: Math.random,
      ...options,
    };
  }

  get connected(): boolean {
    return this.socket !== null && this.socket.readyState === 1;
  }

  start(): void {
    if (!this.stopped) return;
    this.stopped = false;
    this.connect();
  }

  stop(): void {
    this.stopped = true;
    this.clearTimers();
    const s = this.socket;
    this.socket = null;
    if (s) {
      s.onopen = s.onmessage = s.onerror = null;
      s.onclose = null;
      s.close(1000, 'page closed');
    }
    this.opts.onStatus?.('stopped');
  }

  /** Reconnect at once (the page became visible again, or the network came back). */
  reconnectNow(): void {
    if (this.stopped || this.connected) return;
    if (this.retryTimer) {
      clearTimeout(this.retryTimer);
      this.retryTimer = null;
    }
    if (this.socket) return; // a connection attempt is already under way
    this.connect();
  }

  /** The delay before reconnect attempt `n` (0-based), with +-20 % jitter. */
  delayFor(n: number): number {
    const list = this.opts.backoffMs;
    const base = list[Math.min(n, list.length - 1)] ?? 30000;
    return Math.round(base * (0.8 + 0.4 * this.opts.random()));
  }

  private clearTimers(): void {
    if (this.retryTimer) clearTimeout(this.retryTimer);
    if (this.silenceTimer) clearTimeout(this.silenceTimer);
    this.retryTimer = this.silenceTimer = null;
  }

  private armSilence(): void {
    if (this.silenceTimer) clearTimeout(this.silenceTimer);
    this.silenceTimer = setTimeout(() => {
      // Nothing for too long: the link is dead even if the socket has not noticed.
      this.socket?.close(4000, 'silent');
      this.dropped(4000);
    }, this.opts.silenceMs);
  }

  private connect(): void {
    this.opts.onStatus?.(this.hellos === 0 && this.attempt === 0 ? 'connecting' : 'reconnecting', { attempt: this.attempt });
    let socket: SocketLike;
    try {
      socket = this.opts.createSocket(this.opts.url);
    } catch {
      this.socket = null;
      this.scheduleRetry();
      return;
    }
    this.socket = socket;
    socket.onopen = () => {
      if (this.socket !== socket) return;
      this.armSilence();
    };
    socket.onmessage = (ev: MessageEvent) => {
      if (this.socket !== socket) return;
      this.armSilence();
      const msg = parseMessage(ev.data);
      if (!msg) return;
      if (msg.t === 'hello') {
        this.attempt = 0;
        this.hellos++;
        this.opts.onStatus?.('open');
        if (this.hellos > 1) this.opts.onResync?.();
      }
      this.opts.onMessage(msg);
    };
    socket.onerror = () => {
      // onclose follows and handles the retry.
    };
    socket.onclose = (ev: CloseEvent) => {
      if (this.socket !== socket) return;
      this.dropped(ev.code);
    };
  }

  private dropped(code?: number): void {
    const s = this.socket;
    this.socket = null;
    if (s) s.onopen = s.onmessage = s.onerror = s.onclose = null;
    if (this.silenceTimer) clearTimeout(this.silenceTimer);
    this.silenceTimer = null;
    if (this.stopped) return;
    this.scheduleRetry(code);
  }

  private scheduleRetry(code?: number): void {
    const wait = this.delayFor(this.attempt);
    this.opts.onStatus?.('reconnecting', { code, attempt: this.attempt, retryInMs: wait });
    this.attempt++;
    this.retryTimer = setTimeout(() => {
      this.retryTimer = null;
      if (!this.stopped) this.connect();
    }, wait);
  }
}
