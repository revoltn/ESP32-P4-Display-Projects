import { act, fireEvent, screen, waitFor, within } from '@testing-library/react';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import type { HubMessage } from '../api/types';
import { Chime, PATTERNS } from '../lib/chime';
import { fakeAudio } from './audio';
import { alertsState, camera, me } from './fixtures';
import { FakeHub, FakeLive, renderApp } from './harness';

const TS = 1_795_000_000;

function alertMsg(over: Record<string, unknown> = {}): HubMessage {
  return { t: 'alert', camera: 'front', kind: 'motion', ts: TS, event: 'ev9', label: 'person', title: 'Person at Front', still: 'st9', etag: 'x', rule: 'people', ...over } as HubMessage;
}

function setup(unread = 2) {
  const box = { unread };
  const hub = new FakeHub()
    .on('GET /api/v1/cameras', { cameras: [camera('front', 'Front door'), camera('door', 'Doorbell', { type: 'doorbell' })], blink: 'ok' })
    .on('GET /api/v1/events', { events: [], next_cursor: null })
    .on('GET /api/v1/alerts/state', () => alertsState({ unread: box.unread }));
  return { hub, box };
}

/** A first click (or key press) anywhere; repeated until the page's listener is in place, which is a moment after it renders. */
async function gestureUnlocks(kind: 'pointer' | 'key' = 'pointer') {
  await screen.findByTestId('enable-sound');
  await waitFor(() => {
    if (kind === 'pointer') fireEvent.pointerDown(document.body);
    else fireEvent.keyDown(document.body, { key: 'a' });
    expect(screen.queryByTestId('enable-sound')).toBeNull();
  });
}

function send(live: FakeLive, msg: HubMessage) {
  act(() => live.send(msg));
}

beforeEach(() => {
  document.title = 'Blink hub';
  window.localStorage.clear();
});
afterEach(() => {
  vi.useRealTimers();
  vi.unstubAllGlobals();
  vi.restoreAllMocks();
});

describe('the unread count', () => {
  it('shows in the navigation and the page title', async () => {
    const { hub } = setup(3);
    renderApp('/events', hub, me('viewer'));
    const badge = await screen.findByTestId('unread-badge');
    expect(badge).toHaveTextContent('3');
    expect(badge).toHaveAccessibleName('3 unread alerts');
    expect(within(screen.getByRole('navigation', { name: 'Main' })).getByRole('link', { name: /Events/ })).toContainElement(badge);
    await waitFor(() => expect(document.title).toBe('(3) Blink hub'));
  });

  it('is absent at zero, and caps at 99+', async () => {
    const { hub, box } = setup(0);
    const { unmount } = renderApp('/events', hub, me('viewer'));
    await screen.findByRole('heading', { name: 'Events' });
    expect(screen.queryByTestId('unread-badge')).toBeNull();
    expect(document.title).toBe('Blink hub');
    unmount();
    box.unread = 250;
    renderApp('/events', hub, me('viewer'));
    expect(await screen.findByTestId('unread-badge')).toHaveTextContent('99+');
  });

  it('goes up at once on an alert and is then corrected from the hub', async () => {
    const { hub, box } = setup(2);
    const { live } = renderApp('/events', hub, me('viewer'));
    expect(await screen.findByTestId('unread-badge')).toHaveTextContent('2');
    box.unread = 5; // what the hub will say
    send(live, alertMsg());
    expect(screen.getByTestId('unread-badge')).toHaveTextContent('3');
    await waitFor(() => expect(screen.getByTestId('unread-badge')).toHaveTextContent('5'));
  });

  it('is read again on a reconnect, on focus, and when an analysis or a review changes it', async () => {
    const { hub } = setup(1);
    const { live } = renderApp('/events', hub, me('viewer'));
    await screen.findByTestId('unread-badge');
    const calls = () => hub.callsTo('GET', '/api/v1/alerts/state').length;
    let n = calls();
    live.resync();
    await waitFor(() => expect(calls()).toBe(n + 1));
    n = calls();
    act(() => {
      window.dispatchEvent(new Event('focus'));
    });
    await waitFor(() => expect(calls()).toBe(n + 1));
    n = calls();
    send(live, { t: 'event_updated', event: 'ev1', change: 'analysis' });
    await waitFor(() => expect(calls()).toBe(n + 1));
    n = calls();
    send(live, { t: 'event_updated', event: 'ev1', change: 'reviewed' });
    await waitFor(() => expect(calls()).toBe(n + 1));
    n = calls();
    send(live, { t: 'event_updated', event: 'ev1', change: 'stills' }); // nothing to do with the count
    await new Promise((r) => setTimeout(r, 450));
    expect(calls()).toBe(n);
  });

  it('is simply absent from a hub that does not know the route', async () => {
    const hub = new FakeHub().on('GET /api/v1/cameras', { cameras: [], blink: 'ok' }).on('GET /api/v1/events', { events: [], next_cursor: null });
    renderApp('/events', hub, me('viewer'));
    await screen.findByRole('heading', { name: 'Events' });
    expect(screen.queryByTestId('unread-badge')).toBeNull();
  });
});

describe('toasts', () => {
  it('show the still, the title, the camera and a link to the event, in a live region', async () => {
    const { hub } = setup();
    const { live } = renderApp('/events', hub, me('viewer'));
    const region = await screen.findByRole('region', { name: 'New alerts' });
    expect(region).toHaveAttribute('aria-live', 'polite');
    expect(region).toBeEmptyDOMElement();
    send(live, alertMsg());
    const toast = await within(region).findByTestId('toast');
    expect(within(toast).getByText('Person at Front')).toBeInTheDocument();
    await waitFor(() => expect(toast).toHaveTextContent('Front door · Person'));
    const link = within(toast).getByRole('link');
    expect(link).toHaveAttribute('href', '/events/ev9');
    const img = toast.querySelector('img')!;
    expect(img.getAttribute('src')).toMatch(/^\/api\/v1\/stills\/st9\?/);
    expect(img.getAttribute('alt')).toBe('');
  });

  it('show the bell instead when the picture cannot be fetched', async () => {
    const { hub } = setup();
    const { live } = renderApp('/events', hub, me('viewer'));
    await screen.findByRole('region', { name: 'New alerts' });
    send(live, alertMsg());
    const toast = await screen.findByTestId('toast');
    fireEvent.error(toast.querySelector('img')!);
    await waitFor(() => expect(toast.querySelector('img')).toBeNull());
    expect(toast.querySelector('.toast-icon svg')).not.toBeNull();
    expect(within(toast).getByText('Person at Front')).toBeInTheDocument();
  });

  it('say Doorbell for a press, with no picture when none was sent', async () => {
    const { hub } = setup();
    const { live } = renderApp('/events', hub, me('viewer'));
    await screen.findByRole('region', { name: 'New alerts' });
    send(live, { t: 'doorbell', camera: 'door', ts: TS } as HubMessage);
    const toast = await screen.findByTestId('toast');
    expect(toast).toHaveTextContent('Doorbell at Doorbell');
    expect(toast.querySelector('img')).toBeNull();
    expect(toast.querySelector('a')).toBeNull(); // no event to open yet
  });

  it('stack, newest first, four at most, and a repeat of an event replaces its toast', async () => {
    const { hub } = setup();
    const { live } = renderApp('/events', hub, me('viewer'));
    await screen.findByRole('region', { name: 'New alerts' });
    for (let i = 1; i <= 5; i++) send(live, alertMsg({ event: `e${i}`, title: `Alert ${i}` }));
    let toasts = await screen.findAllByTestId('toast');
    expect(toasts.map((t) => within(t).getByRole('link').getAttribute('href'))).toEqual(['/events/e5', '/events/e4', '/events/e3', '/events/e2']);
    send(live, alertMsg({ event: 'e3', title: 'Alert 3 again' }));
    toasts = screen.getAllByTestId('toast');
    expect(toasts).toHaveLength(4);
    expect(toasts[0]).toHaveTextContent('Alert 3 again');
  });

  it('go by themselves after 10 s, but not while the pointer is on them', async () => {
    vi.useFakeTimers({ shouldAdvanceTime: true });
    const { hub } = setup();
    const { live } = renderApp('/events', hub, me('viewer'));
    await screen.findByRole('region', { name: 'New alerts' });
    send(live, alertMsg());
    const toast = await screen.findByTestId('toast');
    act(() => void vi.advanceTimersByTime(9000));
    expect(screen.getByTestId('toast')).toBeInTheDocument();
    fireEvent.mouseEnter(toast);
    act(() => void vi.advanceTimersByTime(30_000));
    expect(screen.getByTestId('toast')).toBeInTheDocument();
    fireEvent.mouseLeave(toast);
    act(() => void vi.advanceTimersByTime(9000));
    expect(screen.getByTestId('toast')).toBeInTheDocument();
    act(() => void vi.advanceTimersByTime(1500));
    expect(screen.queryByTestId('toast')).toBeNull();
  });

  it('a doorbell toast stays 20 s', async () => {
    vi.useFakeTimers({ shouldAdvanceTime: true });
    const { hub } = setup();
    const { live } = renderApp('/events', hub, me('viewer'));
    await screen.findByRole('region', { name: 'New alerts' });
    send(live, { t: 'doorbell', camera: 'door', ts: TS } as HubMessage);
    await screen.findByTestId('toast');
    act(() => void vi.advanceTimersByTime(15_000));
    expect(screen.getByTestId('toast')).toBeInTheDocument();
    act(() => void vi.advanceTimersByTime(5500));
    expect(screen.queryByTestId('toast')).toBeNull();
  });

  it('can be dismissed, and opening the event dismisses it', async () => {
    const { hub } = setup();
    const { live } = renderApp('/events', hub, me('viewer'));
    await screen.findByRole('region', { name: 'New alerts' });
    send(live, alertMsg());
    fireEvent.click(await screen.findByRole('button', { name: /Dismiss: Person at Front/ }));
    expect(screen.queryByTestId('toast')).toBeNull();
    send(live, alertMsg({ event: 'e2' }));
    fireEvent.click(within(await screen.findByTestId('toast')).getByRole('link'));
    expect(screen.queryByTestId('toast')).toBeNull();
  });
});

describe('the sound', () => {
  function audio(initial = 'suspended') {
    const a = fakeAudio(initial);
    return { ...a, chime: new Chime(() => a.ctx) };
  }

  it('asks for one gesture first: "Enable sound" shows until the page has been used', async () => {
    const { hub } = setup();
    const a = audio();
    const { live } = renderApp('/events', hub, me('viewer'), new FakeLive(), a.chime);
    const gate = await screen.findByTestId('enable-sound');
    send(live, alertMsg());
    expect(a.started).toHaveLength(0); // silent before the gesture
    fireEvent.click(gate);
    await waitFor(() => expect(screen.queryByTestId('enable-sound')).toBeNull());
    expect(a.started.map((s) => s.hz)).toEqual(PATTERNS.alert.map((n) => n.hz)); // a preview of the sound
    a.started.length = 0;
    send(live, alertMsg({ event: 'ev10' }));
    expect(a.started.map((s) => s.hz)).toEqual(PATTERNS.alert.map((n) => n.hz));
  });

  it('any first click, key press or tap also unlocks it, with no button needed', async () => {
    const { hub } = setup();
    const a = audio();
    renderApp('/events', hub, me('viewer'), new FakeLive(), a.chime);
    await gestureUnlocks('key');
    expect(a.ctx.resume).toHaveBeenCalled();
  });

  it('a doorbell press makes the ding-dong', async () => {
    const { hub } = setup();
    const a = audio('running');
    const { live } = renderApp('/events', hub, me('viewer'), new FakeLive(), a.chime);
    await gestureUnlocks();
    send(live, { t: 'doorbell', camera: 'door', ts: TS } as HubMessage);
    expect(a.started.map((s) => s.hz)).toEqual(PATTERNS.doorbell.map((n) => n.hz));
  });

  it('plays once for one press even when the doorbell message and the alert both arrive', async () => {
    const { hub } = setup();
    const a = audio('running');
    const { live } = renderApp('/events', hub, me('viewer'), new FakeLive(), a.chime);
    await gestureUnlocks();
    send(live, { t: 'doorbell', camera: 'door', ts: TS } as HubMessage);
    send(live, alertMsg({ camera: 'door', kind: 'doorbell', event: 'evd' }));
    expect(a.started).toHaveLength(2);
    send(live, alertMsg({ camera: 'door', kind: 'doorbell', event: 'evd' }));
    expect(a.started).toHaveLength(2); // the same event again
  });

  it('can be turned off in this browser; that is remembered and the button goes away', async () => {
    const { hub } = setup();
    const a = audio('running');
    const { live, unmount } = renderApp('/events', hub, me('viewer'), new FakeLive(), a.chime);
    await screen.findByRole('heading', { name: 'Events' });
    fireEvent.click(screen.getByLabelText('Play a sound for new alerts'));
    expect(window.localStorage.getItem('blinkhub.alerts.sound')).toBe('off');
    expect(screen.queryByTestId('enable-sound')).toBeNull();
    send(live, alertMsg());
    expect(a.started).toHaveLength(0);
    expect(screen.getByTestId('toast')).toBeInTheDocument(); // the toast still shows
    unmount();
    renderApp('/events', setup().hub, me('viewer'), new FakeLive(), a.chime);
    await screen.findByRole('heading', { name: 'Events' });
    expect(screen.getByLabelText('Play a sound for new alerts')).not.toBeChecked();
  });

  it('works when the browser will not store anything', async () => {
    vi.spyOn(Storage.prototype, 'getItem').mockImplementation(() => {
      throw new Error('blocked');
    });
    vi.spyOn(Storage.prototype, 'setItem').mockImplementation(() => {
      throw new Error('blocked');
    });
    const { hub } = setup();
    const a = audio();
    renderApp('/events', hub, me('viewer'), new FakeLive(), a.chime);
    fireEvent.click(await screen.findByTestId('enable-sound'));
    await waitFor(() => expect(screen.queryByTestId('enable-sound')).toBeNull());
    fireEvent.click(screen.getByLabelText('Play a sound for new alerts')); // does not throw
  });

  it('has a test button', async () => {
    const { hub } = setup();
    const a = audio('running');
    renderApp('/events', hub, me('viewer'), new FakeLive(), a.chime);
    fireEvent.click(await screen.findByRole('button', { name: 'Play a test sound' }));
    await waitFor(() => expect(a.started).toHaveLength(2));
  });
});

describe('desktop notifications', () => {
  class FakeNotification {
    static permission = 'default';
    static requestPermission = vi.fn(async () => {
      FakeNotification.permission = 'granted';
      return 'granted';
    });
    static made: FakeNotification[] = [];
    onclick: null | (() => void) = null;
    close = vi.fn();
    constructor(
      public title: string,
      public options?: { body?: string; tag?: string },
    ) {
      FakeNotification.made.push(this);
    }
  }

  beforeEach(() => {
    FakeNotification.permission = 'default';
    FakeNotification.made = [];
    FakeNotification.requestPermission.mockClear();
    vi.stubGlobal('Notification', FakeNotification);
  });

  function away(hidden: boolean) {
    vi.spyOn(document, 'hidden', 'get').mockReturnValue(hidden);
    vi.spyOn(document, 'hasFocus').mockReturnValue(!hidden);
  }

  it('never asks for permission by itself', async () => {
    const { hub } = setup();
    const { live } = renderApp('/events', hub, me('viewer'));
    await screen.findByRole('heading', { name: 'Events' });
    away(true);
    send(live, alertMsg());
    expect(FakeNotification.requestPermission).not.toHaveBeenCalled();
    expect(FakeNotification.made).toHaveLength(0);
    expect(screen.getByLabelText('Desktop notifications')).not.toBeChecked();
  });

  it('asks once, when the person turns it on, and then notifies while they are looking elsewhere', async () => {
    const { hub } = setup();
    const { live } = renderApp('/events', hub, me('viewer'));
    await screen.findByRole('heading', { name: 'Events' });
    fireEvent.click(screen.getByLabelText('Desktop notifications'));
    await waitFor(() => expect(screen.getByLabelText('Desktop notifications')).toBeChecked());
    expect(FakeNotification.requestPermission).toHaveBeenCalledTimes(1);
    expect(window.localStorage.getItem('blinkhub.alerts.desktop')).toBe('on');

    away(false); // the tab is in front: the toast is enough
    send(live, alertMsg());
    expect(FakeNotification.made).toHaveLength(0);

    away(true);
    send(live, alertMsg({ event: 'ev10', title: 'Person at Back' }));
    expect(FakeNotification.made).toHaveLength(1);
    expect(FakeNotification.made[0]).toMatchObject({ title: 'Person at Back', options: { tag: 'ev:ev10' } });

    // Clicking it brings the tab forward and opens the event.
    const focus = vi.spyOn(window, 'focus').mockImplementation(() => undefined);
    act(() => FakeNotification.made[0]!.onclick?.());
    expect(focus).toHaveBeenCalled();
    expect(FakeNotification.made[0]!.close).toHaveBeenCalled();
  });

  it('stays off when the browser says no, and can be switched off again', async () => {
    FakeNotification.requestPermission.mockImplementation(async () => {
      FakeNotification.permission = 'denied';
      return 'denied';
    });
    const { hub } = setup();
    renderApp('/events', hub, me('viewer'));
    await screen.findByRole('heading', { name: 'Events' });
    fireEvent.click(screen.getByLabelText('Desktop notifications'));
    await waitFor(() => expect(screen.getByLabelText('Desktop notifications')).toBeDisabled());
    expect(screen.getByLabelText('Desktop notifications')).not.toBeChecked();
    expect(screen.getByText(/blocked for this site/)).toBeInTheDocument();
  });

  it('says so when the browser cannot show them', async () => {
    vi.stubGlobal('Notification', undefined);
    const { hub } = setup();
    renderApp('/events', hub, me('viewer'));
    await screen.findByRole('heading', { name: 'Events' });
    expect(screen.getByLabelText('Desktop notifications')).toBeDisabled();
    expect(screen.getByText(/cannot show desktop notifications/)).toBeInTheDocument();
  });
});

describe('an expired sign-in', () => {
  it('is told, so alerts do not stop silently: the socket is down and /me says 401', async () => {
    vi.useFakeTimers({ shouldAdvanceTime: true });
    const { hub } = setup();
    const { live } = renderApp('/events', hub, me('viewer'));
    await screen.findByRole('heading', { name: 'Events' });
    expect(screen.queryByText('Sign in again', { selector: 'strong' })).toBeNull();
    hub.on('GET /api/v1/me', { status: 401, body: { error: 'no_identity' } });
    act(() => live.status('reconnecting'));
    await act(async () => {
      vi.advanceTimersByTime(3100);
    });
    const notice = await screen.findByRole('alert');
    expect(notice).toHaveTextContent('Sign in again');
    expect(notice).toHaveTextContent('new alerts are not arriving');
    const reload = vi.fn();
    vi.stubGlobal('location', { ...window.location, reload });
    fireEvent.click(screen.getByTestId('sign-in-again'));
    expect(reload).toHaveBeenCalled();
    // The socket came back (the person signed in elsewhere): the notice goes.
    act(() => live.status('open'));
    await waitFor(() => expect(screen.queryByRole('alert')).toBeNull());
  });

  it('is not claimed when the hub is simply unreachable', async () => {
    vi.useFakeTimers({ shouldAdvanceTime: true });
    const { hub } = setup();
    const { live } = renderApp('/events', hub, me('viewer'));
    await screen.findByRole('heading', { name: 'Events' });
    hub.on('GET /api/v1/me', { status: 502, body: { error: 'bad_gateway' } });
    act(() => live.status('reconnecting'));
    await act(async () => {
      vi.advanceTimersByTime(3100);
    });
    await act(async () => {
      await Promise.resolve();
    });
    expect(screen.queryByRole('alert')).toBeNull();
    expect(hub.callsTo('GET', '/api/v1/me').length).toBeGreaterThan(1); // it did look
  });

  it('is also told when the alert state itself is refused', async () => {
    const hub = new FakeHub()
      .on('GET /api/v1/cameras', { cameras: [], blink: 'ok' })
      .on('GET /api/v1/events', { events: [], next_cursor: null })
      .on('GET /api/v1/alerts/state', { status: 401, body: { error: 'no_identity' } });
    renderApp('/events', hub, me('viewer'));
    expect(await screen.findByTestId('sign-in-again')).toBeInTheDocument();
  });
});
