// A doorbell press and live view in the web app: the toast's Watch live, and this browser's
// "Open live view when the doorbell is pressed" (when it opens, the countdown, staying open on use,
// and going back to the page the person was on).

import { act, fireEvent, screen, waitFor, within } from '@testing-library/react';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import type { HubMessage } from '../api/types';
import { AUTO_LIVE_KEY } from '../lib/doorbellLive';
import { alertsState, camera, me } from './fixtures';
import { FakeHub, FakeLive, renderApp } from './harness';

const player = vi.hoisted(() => ({ created: 0 }));

vi.mock('mpegts.js', () => ({
  default: {
    isSupported: () => true,
    Events: { ERROR: 'error' },
    createPlayer: () => {
      player.created += 1;
      return {
        on: () => undefined,
        attachMediaElement: () => undefined,
        load: () => undefined,
        pause: () => undefined,
        unload: () => undefined,
        detachMediaElement: () => undefined,
        destroy: () => undefined,
      };
    },
  },
}));

function session(sid: string, cam: string) {
  return { sid, camera: cam, camera_name: cam, state: 'starting', reason: '', detail: '', remaining_s: null, cap_s: 300, ts_ws: `/api/v1/live/${sid}/ts` };
}

function setup(liveReply: unknown = { status: 201, body: session('lv_1', 'door') }) {
  return new FakeHub()
    .on('GET /api/v1/cameras', { cameras: [camera('front', 'Front'), camera('door', 'Doorbell', { type: 'doorbell' })], blink: 'ok' })
    .on('GET /api/v1/events', { events: [], next_cursor: null })
    .on('GET /api/v1/alerts/state', () => alertsState({ unread: 0 }))
    .on('POST /api/v1/live', liveReply)
    .on('DELETE /api/v1/live/lv_1', { status: 204 })
    .on('DELETE /api/v1/live/lv_2', { status: 204 });
}

const nowS = () => Math.floor(Date.now() / 1000);
const press = (over: Record<string, unknown> = {}) => ({ t: 'doorbell', camera: 'door', ts: nowS(), ...over }) as HubMessage;

function send(live: FakeLive, msg: HubMessage) {
  act(() => live.send(msg));
}

function streaming(live: FakeLive, sid = 'lv_1', cam = 'door') {
  send(live, { t: 'live', sid, camera: cam, state: 'streaming', reason: '', detail: null, remaining_s: 290 } as HubMessage);
}

/** The page is up and its socket open (the header says Live), so a message reaches every listener. */
async function ready(heading: string) {
  await screen.findByRole('heading', { name: heading });
  await waitFor(() => expect(screen.getAllByTestId('live-status')[0]).toHaveAttribute('data-status', 'open'));
}

const advance = (ms: number) => act(() => void vi.advanceTimersByTime(ms));

beforeEach(() => {
  window.localStorage.clear();
  player.created = 0;
  Object.defineProperty(HTMLMediaElement.prototype, 'play', { configurable: true, value: vi.fn().mockResolvedValue(undefined) });
  Object.defineProperty(HTMLMediaElement.prototype, 'pause', { configurable: true, value: vi.fn() });
});
afterEach(() => {
  vi.useRealTimers();
  vi.restoreAllMocks();
});

describe('Watch live on a doorbell toast', () => {
  it('opens the doorbell camera live view over the page; the toast stays and the view does not close by itself', async () => {
    const hub = setup();
    const { live } = renderApp('/events', hub, me('viewer'));
    await ready('Events');
    send(live, press());
    const toast = await screen.findByTestId('toast');
    const watch = within(toast).getByRole('button', { name: 'Watch live: Doorbell' });
    expect(watch).toHaveTextContent('Watch live');
    fireEvent.click(watch);

    const dialog = await screen.findByRole('dialog', { name: 'Live view: Doorbell' });
    await waitFor(() => expect(hub.callsTo('POST', '/api/v1/live')).toHaveLength(1));
    expect(hub.callsTo('POST', '/api/v1/live')[0]!.body).toEqual({ camera: 'door' });
    expect(screen.getByTestId('toast')).toBeInTheDocument();
    expect(within(dialog).queryByTestId('live-auto')).toBeNull(); // opened by hand: an ordinary view
    expect(screen.getByRole('heading', { name: 'Events' })).toBeInTheDocument(); // still on the same page underneath
  });

  it('a movement toast has no Watch live', async () => {
    const hub = setup();
    const { live } = renderApp('/events', hub, me('viewer'));
    await ready('Events');
    send(live, { t: 'alert', camera: 'front', kind: 'motion', ts: nowS(), event: 'ev1', label: 'person', title: 'Person at Front' } as HubMessage);
    const toast = await screen.findByTestId('toast');
    expect(within(toast).queryByTestId('toast-watch')).toBeNull();
  });

  it('when the hub refuses, the view says why and the toast stays', async () => {
    const hub = setup({ status: 409, body: { error: 'live_resting', detail: 'Doorbell rests for 40 s after a 5-minute live view', retry_after_s: 40 } });
    const { live } = renderApp('/events', hub, me('viewer'));
    await ready('Events');
    send(live, press());
    fireEvent.click(within(await screen.findByTestId('toast')).getByTestId('toast-watch'));
    const dialog = await screen.findByRole('dialog');
    await waitFor(() => expect(within(dialog).getByTestId('live-status')).toHaveTextContent('Doorbell rests for 40 s'));
    expect(screen.getByTestId('toast')).toBeInTheDocument();
    expect(player.created).toBe(0);
  });
});

describe('Open live view when the doorbell is pressed', () => {
  it('is off by default: a press gives the toast only; the bell menu turns it on and remembers it', async () => {
    const hub = setup();
    const { live } = renderApp('/events', hub, me('viewer', { live_doorbell_s: 45 }));
    await ready('Events');
    send(live, press());
    await screen.findByTestId('toast');
    expect(screen.queryByRole('dialog')).toBeNull();
    expect(hub.callsTo('POST', '/api/v1/live')).toHaveLength(0);

    const box = screen.getByRole('checkbox', { name: 'Open live view when the doorbell is pressed' });
    expect(box).not.toBeChecked();
    expect(screen.getByText(/closes by itself 45 s after the picture starts/)).toBeInTheDocument();
    fireEvent.click(box);
    expect(box).toBeChecked();
    expect(window.localStorage.getItem(AUTO_LIVE_KEY)).toBe('on');
  });

  it('opens on a fresh press, counts down from the picture, closes after the limit and stays on the page', async () => {
    vi.useFakeTimers({ shouldAdvanceTime: true });
    window.localStorage.setItem(AUTO_LIVE_KEY, 'on');
    const hub = setup();
    const { live } = renderApp('/events', hub, me('viewer', { live_doorbell_s: 15 }));
    await ready('Events');
    send(live, press());

    const dialog = await screen.findByRole('dialog', { name: /Live view/ });
    expect(within(dialog).getByTestId('live-auto')).toHaveTextContent('Opened by the doorbell - closes 15 s after the picture starts');
    await waitFor(() => expect(hub.callsTo('POST', '/api/v1/live')).toHaveLength(1));
    expect(hub.callsTo('POST', '/api/v1/live')[0]!.body).toEqual({ camera: 'door' });
    expect(screen.getByTestId('toast')).toBeInTheDocument(); // the toast and the tile highlight as usual

    await waitFor(() => expect(player.created).toBe(1));
    streaming(live);
    await waitFor(() => expect(within(dialog).getByTestId('live-auto')).toHaveTextContent('Opened by the doorbell - closes in 15 s'));
    advance(5000);
    expect(within(dialog).getByTestId('live-auto')).toHaveTextContent('closes in 10 s');
    advance(10_500);
    await waitFor(() => expect(screen.queryByRole('dialog')).toBeNull());
    await waitFor(() => expect(hub.callsTo('DELETE', '/api/v1/live/lv_1')).toHaveLength(1));
    expect(screen.getByRole('heading', { name: 'Events' })).toBeInTheDocument();
  });

  it('a click, tap or key inside the view keeps it open; Close still closes it', async () => {
    vi.useFakeTimers({ shouldAdvanceTime: true });
    window.localStorage.setItem(AUTO_LIVE_KEY, 'on');
    const hub = setup();
    const { live } = renderApp('/events', hub, me('viewer', { live_doorbell_s: 15 }));
    await ready('Events');
    send(live, press());
    const dialog = await screen.findByRole('dialog');
    await waitFor(() => expect(player.created).toBe(1));
    streaming(live);
    await waitFor(() => expect(within(dialog).getByTestId('live-auto')).toHaveTextContent('closes in 15 s'));
    advance(3000);
    fireEvent.pointerDown(within(dialog).getByRole('heading', { name: 'Doorbell' }));
    expect(within(dialog).getByTestId('live-auto')).toHaveTextContent('Staying open');
    advance(60_000);
    expect(screen.getByRole('dialog')).toBeInTheDocument();
    fireEvent.click(within(dialog).getByRole('button', { name: 'Stop' }));
    await waitFor(() => expect(screen.queryByRole('dialog')).toBeNull());
  });

  it('a key press inside the view counts as using it', async () => {
    vi.useFakeTimers({ shouldAdvanceTime: true });
    window.localStorage.setItem(AUTO_LIVE_KEY, 'on');
    const hub = setup();
    const { live } = renderApp('/events', hub, me('viewer', { live_doorbell_s: 15 }));
    await ready('Events');
    send(live, press());
    const dialog = await screen.findByRole('dialog');
    await waitFor(() => expect(player.created).toBe(1));
    streaming(live);
    fireEvent.keyDown(within(dialog).getByRole('button', { name: 'Stop' }), { key: 'Tab' });
    expect(within(dialog).getByTestId('live-auto')).toHaveTextContent('Staying open');
    advance(20_000);
    expect(screen.getByRole('dialog')).toBeInTheDocument();
  });

  it('goes back to the page the person was on when it closes by itself', async () => {
    vi.useFakeTimers({ shouldAdvanceTime: true });
    window.localStorage.setItem(AUTO_LIVE_KEY, 'on');
    const hub = setup();
    const { live } = renderApp('/events', hub, me('viewer', { live_doorbell_s: 15 }));
    await ready('Events');
    send(live, press());
    await screen.findByRole('dialog');
    await waitFor(() => expect(player.created).toBe(1));
    streaming(live);
    // Something outside the view moves the page (here the navigation; the back button would do the same).
    fireEvent.click(within(screen.getByRole('navigation', { name: 'Main' })).getByRole('link', { name: 'Cameras' }));
    await screen.findByRole('heading', { name: 'Cameras' });
    expect(screen.getByRole('dialog')).toBeInTheDocument(); // the view stays over whatever page is open
    advance(16_000);
    await waitFor(() => expect(screen.queryByRole('dialog')).toBeNull());
    expect(await screen.findByRole('heading', { name: 'Events' })).toBeInTheDocument();
  });

  it('never in a hidden tab: toast and sound only', async () => {
    window.localStorage.setItem(AUTO_LIVE_KEY, 'on');
    const hub = setup();
    const { live } = renderApp('/events', hub, me('viewer'));
    await ready('Events');
    vi.spyOn(document, 'visibilityState', 'get').mockReturnValue('hidden');
    send(live, press());
    await screen.findByTestId('toast');
    expect(screen.queryByRole('dialog')).toBeNull();
    expect(hub.callsTo('POST', '/api/v1/live')).toHaveLength(0);
  });

  it('never for a press older than 30 s', async () => {
    window.localStorage.setItem(AUTO_LIVE_KEY, 'on');
    const hub = setup();
    const { live } = renderApp('/events', hub, me('viewer'));
    await ready('Events');
    send(live, press({ ts: nowS() - 31 }));
    await screen.findByTestId('toast');
    expect(screen.queryByRole('dialog')).toBeNull();
    expect(hub.callsTo('POST', '/api/v1/live')).toHaveLength(0);
  });

  it('never for a repeat press inside the dedupe window, nor for the alert of the same press', async () => {
    window.localStorage.setItem(AUTO_LIVE_KEY, 'on');
    const hub = setup();
    const { live } = renderApp('/events', hub, me('viewer'));
    await ready('Events');
    send(live, press({ event: 'evp' }));
    const dialog = await screen.findByRole('dialog');
    fireEvent.click(within(dialog).getByRole('button', { name: 'Stop' }));
    await waitFor(() => expect(screen.queryByRole('dialog')).toBeNull());
    send(live, { t: 'alert', camera: 'door', kind: 'doorbell', ts: nowS(), event: 'evp', title: 'Doorbell at Doorbell' } as HubMessage);
    send(live, press({ ts: nowS() + 5 }));
    await screen.findAllByTestId('toast');
    expect(screen.queryByRole('dialog')).toBeNull();
    expect(hub.callsTo('POST', '/api/v1/live')).toHaveLength(1);
  });

  it('never over a live view that is already open', async () => {
    window.localStorage.setItem(AUTO_LIVE_KEY, 'on');
    const hub = setup({ status: 201, body: session('lv_2', 'front') });
    const { live } = renderApp('/', hub, me('viewer'));
    fireEvent.click(await screen.findByRole('button', { name: 'Watch Front live' }));
    await screen.findByRole('dialog', { name: 'Live view: Front' });
    await waitFor(() => expect(hub.callsTo('POST', '/api/v1/live')).toHaveLength(1));
    send(live, press());
    await screen.findByTestId('toast');
    expect(screen.getAllByRole('dialog')).toHaveLength(1);
    expect(screen.getByRole('dialog', { name: 'Live view: Front' })).toBeInTheDocument();
    expect(hub.callsTo('POST', '/api/v1/live')).toHaveLength(1);
  });
});
