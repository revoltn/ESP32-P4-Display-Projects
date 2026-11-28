import { fireEvent, screen, waitFor, within } from '@testing-library/react';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { formatRemaining, liveEndText, liveSocketUrl } from '../api/liveView';
import { camera, me } from './fixtures';
import { FakeHub, renderApp } from './harness';

const player = vi.hoisted(() => ({
  created: [] as { url: string }[],
  destroyed: 0,
}));

vi.mock('mpegts.js', () => ({
  default: {
    isSupported: () => true,
    Events: { ERROR: 'error' },
    createPlayer: (source: { url: string }) => {
      player.created.push({ url: source.url });
      return {
        on: () => undefined,
        attachMediaElement: () => undefined,
        load: () => undefined,
        pause: () => undefined,
        unload: () => undefined,
        detachMediaElement: () => undefined,
        destroy: () => {
          player.destroyed += 1;
        },
      };
    },
  },
}));

const SESSION = {
  sid: 'lv_1',
  camera: 'front',
  camera_name: 'Front',
  state: 'starting',
  reason: '',
  detail: '',
  remaining_s: null,
  cap_s: 300,
  ts_ws: '/api/v1/live/lv_1/ts',
};

function hubWith(liveReply: unknown) {
  return new FakeHub()
    .on('GET /api/v1/cameras', { cameras: [camera('front', 'Front')], blink: 'ok' })
    .on('POST /api/v1/live', liveReply)
    .on('DELETE /api/v1/live/lv_1', { status: 204 });
}

beforeEach(() => {
  player.created = [];
  player.destroyed = 0;
  Object.defineProperty(HTMLMediaElement.prototype, 'play', { configurable: true, value: vi.fn().mockResolvedValue(undefined) });
  Object.defineProperty(HTMLMediaElement.prototype, 'pause', { configurable: true, value: vi.fn() });
});

afterEach(() => {
  vi.restoreAllMocks();
});

describe('live view from a dashboard tile', () => {
  it('tapping the still starts live view, shows the countdown and stops on Stop', async () => {
    const hub = hubWith({ status: 201, body: SESSION });
    const { live } = renderApp('/', hub, me('viewer'));
    fireEvent.click(await screen.findByRole('button', { name: 'Watch Front live' }));

    const dialog = await screen.findByRole('dialog', { name: 'Live view: Front' });
    await waitFor(() => expect(within(dialog).getByTestId('live-status')).toHaveTextContent('Waking the camera'));
    expect(hub.callsTo('POST', '/api/v1/live')[0]?.body).toEqual({ camera: 'front' });
    await waitFor(() => expect(player.created).toHaveLength(1));
    expect(player.created[0]!.url).toBe('ws://localhost:3000/api/v1/live/lv_1/ts'.replace('localhost:3000', window.location.host));

    live.send({ t: 'live', sid: 'lv_1', camera: 'front', state: 'streaming', reason: '', detail: null, remaining_s: 290 });
    await waitFor(() => expect(within(dialog).getByTestId('live-status')).toHaveTextContent('Live · 4:50 left'));

    fireEvent.click(within(dialog).getByRole('button', { name: 'Stop' }));
    await waitFor(() => expect(screen.queryByRole('dialog')).not.toBeInTheDocument());
    await waitFor(() => expect(hub.callsTo('DELETE', '/api/v1/live/lv_1')).toHaveLength(1));
    expect(player.destroyed).toBeGreaterThanOrEqual(1);
  });

  it('says why the hub refused, and how long to wait', async () => {
    const hub = hubWith({
      status: 429,
      body: { error: 'live_cooldown', detail: 'Front waits 100 s after a failed live view (no automatic retries)', retry_after_s: 100 },
    });
    renderApp('/', hub, me('viewer'));
    fireEvent.click(await screen.findByRole('button', { name: 'Watch Front live' }));
    const dialog = await screen.findByRole('dialog');
    await waitFor(() => expect(within(dialog).getByTestId('live-status')).toHaveTextContent('Front waits 100 s'));
    expect(within(dialog).getByRole('button', { name: /Watch again \(wait 100 s\)/ })).toBeInTheDocument();
    expect(player.created).toHaveLength(0);
  });

  it('shows the end of a session in words and lets the viewer close it', async () => {
    const hub = hubWith({ status: 201, body: SESSION });
    const { live } = renderApp('/', hub, me('viewer'));
    fireEvent.click(await screen.findByRole('button', { name: 'Watch Front live' }));
    const dialog = await screen.findByRole('dialog');
    await waitFor(() => expect(player.created).toHaveLength(1));
    live.send({ t: 'live', sid: 'lv_1', camera: 'front', state: 'ended', reason: 'cap', detail: null, remaining_s: null });
    await waitFor(() => expect(within(dialog).getByTestId('live-status')).toHaveTextContent('5-minute limit'));
    fireEvent.click(within(dialog).getByRole('button', { name: 'Close' }));
    await waitFor(() => expect(screen.queryByRole('dialog')).not.toBeInTheDocument());
  });

  it('keeps the events link on the tile', async () => {
    renderApp('/', hubWith({ status: 201, body: SESSION }), me('viewer'));
    expect(await screen.findByRole('link', { name: 'Events from Front' })).toHaveAttribute('href', '/events?camera=front');
  });
});

describe('live view helpers', () => {
  it('builds the socket address and formats time and reasons', () => {
    expect(liveSocketUrl('/api/v1/live/x/ts', { protocol: 'https:', host: 'cam.example' })).toBe('wss://cam.example/api/v1/live/x/ts');
    expect(liveSocketUrl('/p', { protocol: 'http:', host: 'h:1' })).toBe('ws://h:1/p');
    expect(formatRemaining(290)).toBe('4:50');
    expect(formatRemaining(-3)).toBe('0:00');
    expect(liveEndText('preempted')).toMatch(/one live view at a time/);
    expect(liveEndText('x', 'Hub said so')).toBe('Hub said so');
  });
});
