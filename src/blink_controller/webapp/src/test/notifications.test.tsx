// The Notifications page and the bell menu's part about the phone app: each state of this device, turning
// notifications on (the permission prompt only on that click), a test, my devices, my preferences, the admin's view.

import { fireEvent, render, screen, waitFor, within } from '@testing-library/react';
import { MemoryRouter } from 'react-router';
import { describe, expect, it, vi } from 'vitest';
import type { PushDevice } from '../api/push';
import { AppRoutes, SessionFallback } from '../App';
import { Chime } from '../lib/chime';
import { AlertsProvider } from '../state/alerts';
import { LiveProvider } from '../state/live';
import { PushProvider, type PushEnv } from '../state/push';
import { SessionProvider } from '../state/session';
import { alertsState, camera, me } from './fixtures';
import { FakeHub, FakeLive } from './harness';

const KEY_BYTES = new Uint8Array(65).map((_, i) => (i === 0 ? 4 : i));
const KEY = btoa(String.fromCharCode(...KEY_BYTES)).replace(/\+/g, '-').replace(/\//g, '_').replace(/=+$/, '');

function device(id: number, over: Partial<PushDevice> = {}): PushDevice {
  return {
    id, user: 'kim', label: 'Chrome on Android', browser: 'Chrome on Android', service: 'fcm.googleapis.com',
    created: 1_800_000_000, seen: 1_800_000_000, last_ok: null, fails: 0, muted: false, mine: true, ...over,
  };
}

function fakeEnv(permission: string, opts: { supported?: boolean; subscribed?: boolean; worker?: boolean } = {}) {
  const sub = {
    endpoint: 'https://fcm.googleapis.com/fcm/send/abc',
    options: { applicationServerKey: KEY_BYTES.buffer },
    toJSON: () => ({ endpoint: 'https://fcm.googleapis.com/fcm/send/abc', keys: { p256dh: 'P'.repeat(87), auth: 'A'.repeat(22) } }),
    unsubscribe: vi.fn(async () => true),
  };
  let current: typeof sub | null = opts.subscribed ? sub : null;
  const subscribe = vi.fn(async (_o: { applicationServerKey: Uint8Array }) => {
    current = sub;
    return sub;
  });
  const notification = { permission, requestPermission: vi.fn(async () => 'granted') };
  const reg = { pushManager: { getSubscription: async () => current, subscribe } } as unknown as ServiceWorkerRegistration;
  const env: PushEnv = {
    notification,
    pushSupported: opts.supported ?? true,
    registration: async () => (opts.worker === false ? null : reg),
  };
  return { env, notification, subscribe, sub };
}

function setup(role: 'admin' | 'viewer' = 'viewer') {
  const hub = new FakeHub()
    .on('GET /api/v1/cameras', { cameras: [camera('front', 'Front'), camera('drive', 'Drive')], blink: 'ok' })
    .on('GET /api/v1/alerts/state', alertsState())
    .on('GET /api/v1/push/key', { key: KEY, enabled: true, pictures: true })
    .on('POST /api/v1/push/subs', device(7))
    .on('GET /api/v1/push/subs', { devices: [], people: role === 'admin' ? [] : null })
    .on('GET /api/v1/me/prefs', {
      on: true, kinds: { doorbell: true, person: true, vehicle: false, animal: false, motion: false, health: false },
      cameras: 'all', quiet: { on: false, start: '22:00', end: '07:00', doorbell: true },
    })
    .on('PUT /api/v1/me/prefs', (call) => call.body)
    .on('POST /api/v1/push/test', { devices: 1, sent: 1, failed: 0, gone: 0 });
  return hub;
}

function renderPage(hub: FakeHub, env: PushEnv, role: 'admin' | 'viewer' = 'viewer', route = '/notifications') {
  hub.on('GET /api/v1/me', me(role, { user: 'kim', name: 'Kim' }));
  hub.install();
  const live = new FakeLive();
  return render(
    <MemoryRouter initialEntries={[route]}>
      <LiveProvider socketFactory={live.factory}>
        <SessionProvider fallback={(load, retry) => <SessionFallback load={load} retry={retry} />}>
          <PushProvider env={env}>
            <AlertsProvider chime={new Chime(() => null)}>
              <AppRoutes />
            </AlertsProvider>
          </PushProvider>
        </SessionProvider>
      </LiveProvider>
    </MemoryRouter>,
  );
}

async function deviceCard() {
  return screen.findByTestId('this-device');
}

describe('this device', () => {
  it('a browser without push says so and how to install the app', async () => {
    const { env } = fakeEnv('default', { supported: false });
    renderPage(setup(), env);
    const card = await deviceCard();
    await waitFor(() => expect(card).toHaveAttribute('data-state', 'unsupported'));
    expect(card).toHaveTextContent('This browser cannot get notifications');
    expect(within(card).getByTestId('install-help')).toHaveTextContent('Add to home screen');
    expect(screen.queryByTestId('push-enable')).toBeNull();
  });

  it('blocked: says where to allow it, and offers no button that cannot work', async () => {
    const { env, notification } = fakeEnv('denied');
    renderPage(setup(), env);
    const card = await deviceCard();
    await waitFor(() => expect(card).toHaveAttribute('data-state', 'blocked'));
    expect(card).toHaveTextContent('Blocked by the browser');
    expect(card).toHaveTextContent('App info');
    expect(screen.queryByTestId('push-enable')).toBeNull();
    expect(notification.requestPermission).not.toHaveBeenCalled();
  });

  it('off: asks for the permission only on the click, subscribes with the hub key and tells the hub', async () => {
    const { env, notification, subscribe } = fakeEnv('default');
    const hub = setup();
    renderPage(hub, env);
    const card = await deviceCard();
    await waitFor(() => expect(card).toHaveAttribute('data-state', 'off'));
    expect(notification.requestPermission).not.toHaveBeenCalled();
    expect(hub.callsTo('POST', '/api/v1/push/subs')).toHaveLength(0);

    fireEvent.click(screen.getByTestId('push-enable'));
    await waitFor(() => expect(card).toHaveAttribute('data-state', 'on'));
    expect(notification.requestPermission).toHaveBeenCalledTimes(1);
    expect(Array.from(subscribe.mock.calls[0]![0].applicationServerKey)).toEqual(Array.from(KEY_BYTES));
    const posted = hub.callsTo('POST', '/api/v1/push/subs');
    expect(posted).toHaveLength(1);
    expect(posted[0]!.body).toEqual({ endpoint: 'https://fcm.googleapis.com/fcm/send/abc', keys: { p256dh: 'P'.repeat(87), auth: 'A'.repeat(22) } });

    fireEvent.click(screen.getByTestId('push-test'));
    expect(await screen.findByTestId('push-tested')).toHaveTextContent('Sent to 1 of your devices');
    expect(hub.callsTo('POST', '/api/v1/push/test')).toHaveLength(1);
  });

  it('a person who says no is told how to try again', async () => {
    const { env, notification } = fakeEnv('default');
    notification.requestPermission.mockResolvedValueOnce('default');
    renderPage(setup(), env);
    fireEvent.click(await screen.findByTestId('push-enable'));
    expect(await screen.findByText(/choose Allow/)).toBeInTheDocument();
    expect(await deviceCard()).toHaveAttribute('data-state', 'off');
  });

  it('on: the app checks in with the hub once, and can be turned off', async () => {
    const { env, sub } = fakeEnv('granted', { subscribed: true });
    const hub = setup().on('DELETE /api/v1/push/subs/7', { status: 204 });
    renderPage(hub, env);
    const card = await deviceCard();
    await waitFor(() => expect(card).toHaveAttribute('data-state', 'on'));
    expect(hub.callsTo('POST', '/api/v1/push/subs')).toHaveLength(1);
    fireEvent.click(screen.getByTestId('push-disable'));
    await waitFor(() => expect(card).toHaveAttribute('data-state', 'off'));
    expect(sub.unsubscribe).toHaveBeenCalled();
    expect(hub.callsTo('DELETE', '/api/v1/push/subs/7')).toHaveLength(1);
  });

  it('a subscription made with an older hub key is replaced', async () => {
    const { env, sub, subscribe } = fakeEnv('granted', { subscribed: true });
    sub.options.applicationServerKey = new Uint8Array(65).buffer;
    renderPage(setup(), env);
    await waitFor(async () => expect(await deviceCard()).toHaveAttribute('data-state', 'on'));
    fireEvent.click(screen.getByTestId('push-disable'));
    await waitFor(async () => expect(await deviceCard()).toHaveAttribute('data-state', 'off'));
    fireEvent.click(screen.getByTestId('push-enable'));
    await waitFor(() => expect(subscribe).toHaveBeenCalled());
  });
});

describe('my devices and preferences', () => {
  it('lists my devices, marks this one, renames and removes', async () => {
    const { env } = fakeEnv('granted', { subscribed: true });
    const hub = setup()
      .on('GET /api/v1/push/subs', { devices: [device(7), device(8, { label: 'Tablet', browser: 'Chrome on Android' })], people: null })
      .on('PATCH /api/v1/push/subs/8', (call) => device(8, call.body as Partial<PushDevice>))
      .on('DELETE /api/v1/push/subs/8', { status: 204 });
    renderPage(hub, env);
    await waitFor(() => expect(screen.getAllByTestId('push-device')).toHaveLength(2));
    const [mine, tablet] = screen.getAllByTestId('push-device');
    await waitFor(() => expect(mine).toHaveTextContent('this device'));
    expect(tablet).not.toHaveTextContent('this device');
    fireEvent.click(within(tablet!).getByRole('button', { name: 'Rename' }));
    fireEvent.change(within(tablet!).getByLabelText('Name'), { target: { value: 'Kitchen tablet' } });
    fireEvent.click(within(tablet!).getByRole('button', { name: 'Save' }));
    await waitFor(() => expect(hub.callsTo('PATCH', '/api/v1/push/subs/8')).toHaveLength(1));
    expect(hub.callsTo('PATCH', '/api/v1/push/subs/8')[0]!.body).toEqual({ label: 'Kitchen tablet' });
    fireEvent.click(within(tablet!).getByRole('button', { name: 'Mute' }));
    await waitFor(() => expect(hub.callsTo('PATCH', '/api/v1/push/subs/8')).toHaveLength(2));
    fireEvent.click(within(tablet!).getByRole('button', { name: 'Remove' }));
    const dialog = await screen.findByRole('dialog');
    expect(dialog).toHaveTextContent('Remove this device?');
    fireEvent.click(within(dialog).getByRole('button', { name: 'Remove' }));
    await waitFor(() => expect(hub.callsTo('DELETE', '/api/v1/push/subs/8')).toHaveLength(1));
  });

  it('saves what I want: kinds, cameras and quiet hours', async () => {
    const { env } = fakeEnv('granted', { subscribed: true });
    const hub = setup();
    renderPage(hub, env);
    await screen.findByTestId('prefs');
    fireEvent.click(screen.getByTestId('kind-vehicle'));
    fireEvent.click(screen.getByLabelText('All cameras'));
    fireEvent.click(await screen.findByLabelText('Drive'));
    fireEvent.click(screen.getByTestId('quiet-on'));
    fireEvent.click(screen.getByTestId('prefs-save'));
    await waitFor(() => expect(hub.callsTo('PUT', '/api/v1/me/prefs')).toHaveLength(1));
    expect(hub.callsTo('PUT', '/api/v1/me/prefs')[0]!.body).toEqual({
      on: true, kinds: { doorbell: true, person: true, vehicle: true, animal: false, motion: false, health: false },
      cameras: ['front'], quiet: { on: true, start: '22:00', end: '07:00', doorbell: true },
    });
    expect(await screen.findByText('Saved.')).toBeInTheDocument();
  });

  it('an admin also sees everyone’s devices and may remove them', async () => {
    const { env } = fakeEnv('granted', { subscribed: true });
    const hub = setup('admin').on('GET /api/v1/push/subs', {
      devices: [device(7), device(9, { user: 'sam', label: 'Sam phone', mine: false })],
      people: [{ user: 'kim', devices: 1 }, { user: 'sam', devices: 1 }],
    });
    renderPage(hub, env, 'admin');
    const all = await screen.findByTestId('everyone-devices');
    expect(all).toHaveTextContent('kim: 1 · sam: 1');
    expect(within(all).getByTestId('other-device')).toHaveTextContent('Sam phone');
  });

  it('a viewer sees no one else’s devices', async () => {
    const { env } = fakeEnv('granted', { subscribed: true });
    renderPage(setup(), env);
    await screen.findByTestId('prefs');
    expect(screen.queryByTestId('everyone-devices')).toBeNull();
  });
});

describe('the bell menu', () => {
  it('says whether this device gets notifications and links to the page', async () => {
    const { env } = fakeEnv('default');
    renderPage(setup(), env, 'viewer', '/');
    const link = await screen.findByTestId('menu-notifications');
    await waitFor(() => expect(link).toHaveTextContent('Notifications on this device: off'));
    expect(screen.getByTestId('menu-app')).toHaveTextContent('Add to home screen');
    fireEvent.click(link);
    expect(await screen.findByRole('heading', { name: 'Notifications', level: 1 })).toBeInTheDocument();
  });
});
