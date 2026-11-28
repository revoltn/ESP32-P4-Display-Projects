import { screen, within } from '@testing-library/react';
import { describe, expect, it } from 'vitest';
import type { PushDescription } from '../api/types';
import { camera, me } from './fixtures';
import { FakeHub, renderApp } from './harness';

function pushState(over: Partial<PushDescription> = {}): PushDescription {
  return {
    state: 'off',
    detail: 'switched off: BLINK_HUB_PUSH not set',
    switches: { config: true, env: false },
    since: null,
    bound: null,
    last_push_age_s: null,
    counts: { doorbell_press: 0, camera_motion: 0, deduped: 0, redelivered: 0, acked: 0, ack_failed: 0, other: {}, rejected: {} },
    client_id: { setting: 'auto', used: null, header_shape: null, account_shape: null, same: null },
    recent: [],
    ...over,
  };
}

function system(push?: PushDescription) {
  return {
    hub: { version: '0.1.0', started_at: '2026-11-20T00:00:00Z', uptime_s: 3600, python: '3.12.9', ffmpeg: '7.1', ffprobe: '7.1' },
    time: { now: 1795000000, utc: '', local: '', timezone: 'Australia/Brisbane', tz_posix: 'AEST-10' },
    share: { network_path: null, total_bytes: 1e12, free_bytes: 5e11, library_bytes: 3e6, cap_bytes: 1e11, clips: 1, events: 1, last_clip_at: null, last_sweep: null },
    ingest: { partial: 0, rejected: 0, stills_failed: 0 },
    pipeline: { queued: 0, processed: 1, stages: ['stills'] },
    blink: { state: 'ok', caps: { snapshot: true, live: true, talk: true, arm: false }, signed_in: true, verification: null },
    ...(push ? { push } : {}),
    devices: [],
    config: { version: 3, etag: 'abc', rejection: null },
    sockets: { devices: 0, web: 1 },
  };
}

function hub(push?: PushDescription) {
  return new FakeHub()
    .on('GET /api/v1/cameras', { cameras: [camera('front', 'Front')], blink: 'ok' })
    .on('GET /api/v1/events', { events: [], next_cursor: null })
    .on('GET /api/v1/system', () => system(push));
}

describe('Blink push on the System page', () => {
  it('says it is off and which of the two switches is missing', async () => {
    renderApp('/system', hub(pushState()), me('admin'));
    const panel = await screen.findByTestId('push-panel');
    expect(within(panel).getByText('off')).toBeInTheDocument();
    expect(panel).toHaveTextContent('system.push_events');
    expect(panel).toHaveTextContent('BLINK_HUB_PUSH=1');
    expect(panel).toHaveTextContent('configuration (on)');
    expect(panel).toHaveTextContent('(off)');
  });

  it('shows the state, counts, the last push and the client id shapes while it runs', async () => {
    const push = pushState({
      state: 'connected',
      detail: '',
      switches: { config: true, env: true },
      bound: true,
      last_push_age_s: 90,
      counts: { doorbell_press: 2, camera_motion: 14, deduped: 1, redelivered: 0, acked: 15, ack_failed: 0, other: { 'media/foo': 1 }, rejected: { stale: 2 } },
      client_id: { setting: 'auto', used: 'header', header_shape: 'digits, 6 chars', account_shape: 'digits, 6 chars', same: true },
      recent: [{ at: 1795000000, kind: 'doorbell_press', camera: 'door', age_s: 1.4, outcome: 'announced' }],
    });
    renderApp('/system', hub(push), me('admin'));
    const panel = await screen.findByTestId('push-panel');
    expect(within(panel).getByText('connected')).toBeInTheDocument();
    expect(panel).toHaveTextContent('Doorbell presses2');
    expect(panel).toHaveTextContent('Motion pushes14');
    expect(panel).toHaveTextContent('stale 2');
    expect(panel).toHaveTextContent('header: digits, 6 chars; account: digits, 6 chars; used the header');
    expect(within(screen.getByTestId('push-recent')).getByText(/doorbell press at door, 1.4 s after Blink stamped it: announced/)).toBeInTheDocument();
    expect(panel).not.toHaveTextContent('Off.');
  });

  it('shows an error with its reason, and an older hub without the block shows no panel', async () => {
    renderApp('/system', hub(pushState({ state: 'error', detail: 'push: no usable Blink client id (home-screen header: absent; account: absent; source setting: auto)', switches: { config: true, env: true } })), me('admin'));
    const panel = await screen.findByTestId('push-panel');
    expect(within(panel).getByText('error')).toBeInTheDocument();
    expect(panel).toHaveTextContent('no usable Blink client id');
  });
});

describe('an older hub', () => {
  it('has no push block and the page still renders', async () => {
    renderApp('/system', hub(undefined), me('admin'));
    await screen.findByRole('heading', { name: 'System' });
    expect(screen.queryByTestId('push-panel')).toBeNull();
  });
});
