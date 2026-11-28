// The health watch in the page (plan 5.2) and a doorbell press's picture arriving after its toast (plan 5.1).

import { screen, waitFor, within, act } from '@testing-library/react';
import { describe, expect, it, vi } from 'vitest';
import type { HealthCheck, HealthResponse, HubMessage } from '../api/types';
import { Chime } from '../lib/chime';
import { camera, event, me } from './fixtures';
import { FakeHub, FakeLive, renderApp } from './harness';

const NOW = Math.floor(Date.now() / 1000);

function check(id: string, title: string, level: HealthCheck['level'], text: string, since: number | null = NOW - 3600): HealthCheck {
  return { id, title, level, text, since };
}

function health(over: Partial<HealthResponse> = {}): HealthResponse {
  return {
    level: 'warn',
    alerts: true,
    checked_at: NOW - 20,
    now: NOW,
    checks: [
      check('display_offline', 'Display offline', 'ok', 'Display Hall is connected.'),
      check('drive_removed', 'Drive removed', 'ok', 'Blink has not reported the drive removed.'),
      check('detector', 'Object detector', 'warn', "The object detector's model file is missing.", NOW - 7200),
      check('card_space', 'Card space', 'unknown', "No display reports its card's free space yet (the firmware does not measure it), so this is not checked.", null),
      check('wifi', 'Display Wi-Fi', 'off', 'Switched off in the configuration.'),
    ],
    ...over,
  };
}

function system() {
  return {
    hub: { version: '0.1.0', started_at: '2026-11-20T00:00:00Z', uptime_s: 3600, python: '3.12.9', ffmpeg: '7.1', ffprobe: '7.1' },
    time: { now: NOW, utc: '', local: '', timezone: 'Australia/Brisbane', tz_posix: 'AEST-10' },
    share: { network_path: null, total_bytes: 1e12, free_bytes: 5e11, library_bytes: 3e6, cap_bytes: 1e11, clips: 1, events: 1, last_clip_at: null, last_sweep: null },
    ingest: { partial: 0, rejected: 0, stills_failed: 0 },
    pipeline: { queued: 0, processed: 1, stages: ['stills', 'detection', 'alerts', 'doorbell'] },
    blink: { state: 'ok', caps: { snapshot: true, live: true, talk: true, arm: false }, signed_in: true, verification: null },
    devices: [],
    config: { version: 3, etag: 'abc', rejection: null },
    sockets: { devices: 0, web: 1 },
  };
}

function setup(answer: () => HealthResponse = () => health()) {
  return new FakeHub()
    .on('GET /api/v1/cameras', { cameras: [camera('front', 'Front'), camera('door', 'Doorbell', { type: 'doorbell' })], blink: 'ok' })
    .on('GET /api/v1/events', { events: [], next_cursor: null })
    .on('GET /api/v1/system', system)
    .on('GET /api/v1/health', () => answer());
}

describe('the header shield', () => {
  it('is amber with the problems in its tooltip, for a viewer too, and links to the Health card', async () => {
    renderApp('/events', setup(), me('viewer'));
    const shield = await screen.findByTestId('health-shield');
    await waitFor(() => expect(shield).toHaveAttribute('data-level', 'warn'));
    expect(shield).toHaveAttribute('title', 'Health: 1 problem - Object detector');
    expect(shield).toHaveAttribute('href', '/system#health');
    expect(shield).toHaveClass('health-warn');
  });

  it('is red for a problem, neutral when all is well, and neutral without an answer', async () => {
    let level: HealthResponse['level'] = 'bad';
    const hub = setup(() =>
      level === 'bad'
        ? health({ level: 'bad', checks: [check('drive_removed', 'Drive removed', 'bad', 'Blink reported the drive removed.')] })
        : health({ level: 'ok', checks: [check('drive_removed', 'Drive removed', 'ok', 'Back.')] }),
    );
    const { live } = renderApp('/events', hub, me('viewer'));
    const shield = await screen.findByTestId('health-shield');
    await waitFor(() => expect(shield).toHaveAttribute('data-level', 'bad'));
    level = 'ok';
    act(() => live.send({ t: 'health', check: 'drive_removed', level: 'ok', was: 'bad', text: 'Recovered: Back.', ts: NOW } as HubMessage));
    await waitFor(() => expect(shield).toHaveAttribute('data-level', 'ok'));
    expect(shield).toHaveAttribute('title', 'Health: everything is working');
  });

  it('stays neutral with a hub older than the health watch', async () => {
    const old = new FakeHub().on('GET /api/v1/cameras', { cameras: [], blink: 'ok' }).on('GET /api/v1/events', { events: [], next_cursor: null });
    renderApp('/events', old, me('viewer'));
    await screen.findByRole('heading', { name: 'Events' });
    await waitFor(() => expect(old.callsTo('GET', '/api/v1/health')).toHaveLength(1));
    const shield = screen.getByTestId('health-shield');
    expect(shield).toHaveAttribute('data-level', 'unknown');
    expect(shield).toHaveAttribute('title', 'Health: not known yet');
  });
});

describe('the Health card', () => {
  it('lists every check with its level, sentence and since when', async () => {
    renderApp('/system', setup(), me('viewer'));
    const card = await screen.findByTestId('health-card');
    const detector = await within(card).findByTestId('health-detector');
    expect(detector).toHaveAttribute('data-level', 'warn');
    expect(detector).toHaveTextContent('Needs attention');
    expect(detector).toHaveTextContent("Object detector The object detector's model file is missing.");
    expect(detector).toHaveTextContent('since');
    expect(detector).toHaveTextContent('2 h ago');
    const cardSpace = within(card).getByTestId('health-card_space');
    expect(cardSpace).toHaveTextContent('Unknown');
    expect(cardSpace).toHaveTextContent('the firmware does not measure it');
    expect(cardSpace).not.toHaveTextContent('since');
    expect(within(card).getByTestId('health-wifi')).toHaveTextContent('Off');
    expect(card).toHaveTextContent('Health: 1 problem - Object detector.');
    expect(card).toHaveTextContent('A change is sent as an alert, and again when it clears.');
    expect(card).toHaveTextContent('checked just now');
  });

  it('says when alerts for health are switched off', async () => {
    renderApp('/system', setup(() => health({ alerts: false })), me('admin'));
    const card = await screen.findByTestId('health-card');
    await waitFor(() => expect(card).toHaveTextContent('Alerts for these are switched off'));
  });
});

describe('a health message', () => {
  it('shows a quiet notice that links to the card, without a sound or an unread count', async () => {
    const chime = new Chime(() => null);
    const play = vi.spyOn(chime, 'play');
    const live = new FakeLive();
    renderApp('/events', setup(), me('viewer'), live, chime);
    await screen.findByRole('region', { name: 'New alerts' });
    act(() => live.send({ t: 'health', check: 'drive_removed', level: 'bad', was: 'ok', text: "Blink reported the Sync Module's USB drive removed 0 min ago.", ts: NOW } as HubMessage));
    const toast = await screen.findByTestId('toast');
    expect(toast).toHaveAttribute('data-kind', 'health');
    expect(toast).toHaveTextContent('Drive removed');
    expect(toast).toHaveTextContent("Blink reported the Sync Module's USB drive removed");
    expect(within(toast).getByRole('link')).toHaveAttribute('href', '/system#health');
    expect(within(toast).queryByTestId('toast-watch')).toBeNull();
    expect(play).not.toHaveBeenCalled();
    expect(screen.queryByTestId('unread-badge')).toBeNull();
    act(() => live.send({ t: 'health', check: 'drive_removed', level: 'ok', was: 'bad', text: 'Recovered: The Sync Module has its drive.', ts: NOW + 60 } as HubMessage));
    await waitFor(() => expect(screen.getAllByTestId('toast')[0]).toHaveTextContent('Drive removed: recovered'));
  });
});

describe('a doorbell press whose picture arrives later', () => {
  it('gets the picture in its toast when the event says it has stills', async () => {
    let stills: { id: string; t_s: number | null; role: string; width: number; height: number; url: string }[] = [];
    const hub = setup().on('GET /api/v1/events/ev_press', () => event({ id: 'ev_press', kind: 'doorbell', camera_id: 'door', source: 'push', clip: null, stills }));
    const live = new FakeLive();
    renderApp('/events', hub, me('viewer'), live);
    await screen.findByRole('region', { name: 'New alerts' });
    act(() => live.send({ t: 'doorbell', camera: 'door', ts: NOW, event: 'ev_press' } as HubMessage));
    act(() => live.send({ t: 'alert', camera: 'door', kind: 'doorbell', ts: NOW, event: 'ev_press', title: 'Doorbell at Doorbell', rule: 'door' } as HubMessage));
    const toast = await screen.findByTestId('toast');
    expect(toast.querySelector('img')).toBeNull(); // the text came first
    stills = [{ id: 'st_snap', t_s: null, role: 'best', width: 640, height: 360, url: '/api/v1/stills/st_snap' }];
    act(() => live.send({ t: 'event_updated', event: 'ev_press', change: 'stills' } as HubMessage));
    await waitFor(() => expect(toast.querySelector('img')?.getAttribute('src')).toMatch(/^\/api\/v1\/stills\/st_snap\?/));
    expect(screen.getAllByTestId('toast')).toHaveLength(1);
    expect(toast).toHaveTextContent('Doorbell at Doorbell');
  });

  it('asks nothing when no toast is waiting for a picture', async () => {
    const hub = setup();
    const live = new FakeLive();
    renderApp('/events', hub, me('viewer'), live);
    await screen.findByRole('region', { name: 'New alerts' });
    act(() => live.send({ t: 'event_updated', event: 'ev_other', change: 'stills' } as HubMessage));
    await new Promise((r) => setTimeout(r, 50));
    expect(hub.callsTo('GET', '/api/v1/events/ev_other')).toHaveLength(0);
  });
});
