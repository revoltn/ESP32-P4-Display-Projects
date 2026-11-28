import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { LiveSocket, liveUrl, parseMessage, type LiveStatus, type SocketLike } from './live';
import type { HubMessage } from './types';

class FakeSocket implements SocketLike {
  static all: FakeSocket[] = [];
  onopen: ((ev: Event) => void) | null = null;
  onmessage: ((ev: MessageEvent) => void) | null = null;
  onclose: ((ev: CloseEvent) => void) | null = null;
  onerror: ((ev: Event) => void) | null = null;
  readyState = 0;
  closed: number | null = null;
  constructor(readonly url: string) {
    FakeSocket.all.push(this);
  }
  open() {
    this.readyState = 1;
    this.onopen?.(new Event('open'));
  }
  send(msg: object) {
    this.onmessage?.({ data: JSON.stringify(msg) } as MessageEvent);
  }
  drop(code = 1006) {
    this.readyState = 3;
    this.onclose?.({ code } as CloseEvent);
  }
  close(code = 1000) {
    this.closed = code;
    this.readyState = 3;
  }
}

const hello = { t: 'hello', ts: 1, hub_version: '0.1.0', config_etag: 'e', blink: 'not_configured' };

describe('the live socket', () => {
  let messages: HubMessage[];
  let statuses: LiveStatus[];
  let resyncs: number;
  let live: LiveSocket;

  beforeEach(() => {
    vi.useFakeTimers();
    FakeSocket.all = [];
    messages = [];
    statuses = [];
    resyncs = 0;
    live = new LiveSocket({
      url: 'ws://hub/api/v1/ws',
      onMessage: (m) => messages.push(m),
      onStatus: (s) => statuses.push(s),
      onResync: () => resyncs++,
      createSocket: (url) => new FakeSocket(url),
      random: () => 0.5, // no jitter
      silenceMs: 75_000,
    });
  });

  afterEach(() => {
    live.stop();
    vi.useRealTimers();
  });

  it('connects, passes messages on, and reports open after hello', () => {
    live.start();
    const s = FakeSocket.all[0]!;
    s.open();
    s.send(hello);
    s.send({ t: 'event', event: 'e1', kind: 'motion', camera: 'front', ts: 5 });
    expect(statuses.at(-1)).toBe('open');
    expect(messages.map((m) => m.t)).toEqual(['hello', 'event']);
    expect(resyncs).toBe(0);
  });

  it('reconnects with back-off 1, 2, 5, 10, 30 s and asks pages to resync after it is back', () => {
    live.start();
    FakeSocket.all[0]!.open();
    FakeSocket.all[0]!.send(hello);

    const waits = [1000, 2000, 5000, 10000, 30000, 30000];
    for (const [i, wait] of waits.entries()) {
      FakeSocket.all[i]!.drop();
      expect(statuses.at(-1)).toBe('reconnecting');
      vi.advanceTimersByTime(wait - 1);
      expect(FakeSocket.all).toHaveLength(i + 1);
      vi.advanceTimersByTime(1);
      expect(FakeSocket.all).toHaveLength(i + 2);
    }
    const back = FakeSocket.all.at(-1)!;
    back.open();
    back.send(hello);
    expect(resyncs).toBe(1);
    expect(statuses.at(-1)).toBe('open');

    // A healthy connection resets the back-off.
    back.drop();
    vi.advanceTimersByTime(1000);
    expect(FakeSocket.all).toHaveLength(waits.length + 2);
  });

  it('treats a silent link as dead', () => {
    live.start();
    const s = FakeSocket.all[0]!;
    s.open();
    s.send(hello);
    vi.advanceTimersByTime(74_000);
    s.send({ t: 'ping', ts: 2 }); // the hub pings after 30 s of quiet
    vi.advanceTimersByTime(74_000);
    expect(s.closed).toBeNull();
    vi.advanceTimersByTime(1_000);
    expect(s.closed).toBe(4000);
    vi.advanceTimersByTime(1000);
    expect(FakeSocket.all).toHaveLength(2);
  });

  it('stays down once stopped', () => {
    live.start();
    FakeSocket.all[0]!.open();
    live.stop();
    expect(FakeSocket.all[0]!.closed).toBe(1000);
    vi.advanceTimersByTime(60_000);
    expect(FakeSocket.all).toHaveLength(1);
    expect(statuses.at(-1)).toBe('stopped');
  });

  it('reconnects at once when asked (page visible again)', () => {
    live.start();
    FakeSocket.all[0]!.drop();
    expect(FakeSocket.all).toHaveLength(1);
    live.reconnectNow();
    expect(FakeSocket.all).toHaveLength(2);
  });

  it('ignores frames that are not hub messages', () => {
    expect(parseMessage('not json')).toBeNull();
    expect(parseMessage('{"x":1}')).toBeNull();
    expect(parseMessage('{"t":"ping","ts":1}')).toEqual({ t: 'ping', ts: 1 });
  });

  it('uses wss behind https', () => {
    expect(liveUrl({ protocol: 'https:', host: 'cams.example.org' })).toBe('wss://cams.example.org/api/v1/ws');
    expect(liveUrl({ protocol: 'http:', host: '127.0.0.1:8781' })).toBe('ws://127.0.0.1:8781/api/v1/ws');
  });
});
