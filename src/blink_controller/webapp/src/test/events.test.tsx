import { fireEvent, screen, waitFor, within } from '@testing-library/react';
import { describe, expect, it } from 'vitest';
import { camera, event, me } from './fixtures';
import { FakeHub, renderApp } from './harness';

const at = (iso: string) => Date.parse(iso) / 1000;

function rows(): HTMLElement[] {
  return screen.queryAllByTestId('event-row');
}

function setup() {
  const older = event({ id: 'e1', ts: at('2026-11-17T23:05:10Z'), start_local: '2026-11-18T09:05:10+10:00', camera_id: 'back_yard' });
  const newer = event({ id: 'e2', ts: at('2026-11-19T14:30:00Z'), start_local: '2026-11-20T00:30:00+10:00', camera_id: 'front' });
  const hub = new FakeHub()
    .on('GET /api/v1/cameras', { cameras: [camera('front', 'Front'), camera('back_yard', 'Back yard')], blink: 'not_configured' })
    .on('GET /api/v1/events', { events: [newer, older], next_cursor: null });
  return { hub, older, newer };
}

describe('the events list', () => {
  it('shows times in the hub zone, not the browser zone', async () => {
    const { hub } = setup();
    renderApp('/events', hub, me('viewer'));
    await waitFor(() => expect(rows()).toHaveLength(2));
    const times = screen.getAllByTestId('event-time').map((e) => e.textContent ?? '');
    // 20 Nov 00:30 and 18 Nov 09:05 in Brisbane; New York would say 19 Nov 09:30 and 17 Nov 18:05.
    expect(times[0]).toMatch(/20 Nov.*00:30|Today 00:30|Yesterday 00:30/);
    expect(times[1]).toMatch(/18 Nov.*09:05/);
    expect(screen.getByText('Times in Australia/Brisbane')).toBeInTheDocument();
    expect(within(rows()[0]!).getByText('Front')).toBeInTheDocument();
  });

  it('puts new events in without a reload and applies changes and deletions', async () => {
    const { hub, newer } = setup();
    const fresh = event({ id: 'e3', ts: at('2026-11-20T01:00:00Z'), start_local: '2026-11-20T11:00:00+10:00', camera_id: 'front' });
    hub.on('GET /api/v1/events/e3', fresh);
    hub.on('GET /api/v1/events/e2', { ...newer, reviewed: true, reviewed_by: ['alex'] });
    const { live } = renderApp('/events', hub, me('viewer'));
    await waitFor(() => expect(rows()).toHaveLength(2));
    const listCalls = hub.callsTo('GET', '/api/v1/events').length;

    live.send({ t: 'event', event: 'e3', kind: 'motion', camera: 'front', ts: fresh.ts, src: null, fresh: null });
    await waitFor(() => expect(rows()).toHaveLength(3));
    expect(rows()[0]).toHaveAttribute('data-event-id', 'e3');
    expect(within(rows()[0]!).getByText('new')).toBeInTheDocument();

    live.send({ t: 'event_updated', event: 'e2', change: 'reviewed' });
    await waitFor(() => expect(within(rows()[1]!).getByText('Reviewed')).toBeInTheDocument());

    live.send({ t: 'event_updated', event: 'e3', change: 'deleted' });
    await waitFor(() => expect(rows()).toHaveLength(2));

    // A system event is not fetched while the list shows camera events.
    live.send({ t: 'event', event: 'sys1', kind: 'system', camera: null, ts: fresh.ts, src: null, fresh: null });
    expect(hub.callsTo('GET', '/api/v1/events/sys1')).toHaveLength(0);
    // No reload of the list happened along the way.
    expect(hub.callsTo('GET', '/api/v1/events').length).toBe(listCalls);
  });

  it('refetches after a reconnect', async () => {
    const { hub } = setup();
    const { live } = renderApp('/events', hub, me('viewer'));
    await waitFor(() => expect(rows()).toHaveLength(2));
    const before = hub.callsTo('GET', '/api/v1/events').length;
    live.resync();
    await waitFor(() => expect(hub.callsTo('GET', '/api/v1/events').length).toBe(before + 1));
  });

  it('keeps filters in the address and sends them to the hub', async () => {
    const { hub } = setup();
    renderApp('/events?camera=front&reviewed=no&from=2026-11-20&to=2026-11-20', hub, me('viewer'));
    await waitFor(() => expect(rows()).toHaveLength(2));
    const url = hub.callsTo('GET', '/api/v1/events')[0]!.url;
    const q = new URLSearchParams(url.split('?')[1]);
    expect(q.getAll('camera')).toEqual(['front']);
    expect(q.get('reviewed')).toBe('false');
    expect(q.get('from')).toBe(String(at('2026-11-19T14:00:00Z')));
    expect(q.get('to')).toBe(String(at('2026-11-20T14:00:00Z')));
    expect(screen.getByRole('button', { name: 'Front' })).toHaveAttribute('aria-pressed', 'true');
    fireEvent.click(screen.getByRole('button', { name: 'Clear filters' }));
    await waitFor(() => {
      const last = hub.callsTo('GET', '/api/v1/events').at(-1)!.url;
      expect(last).toBe('/api/v1/events?kind=camera&limit=50');
    });
  });
});

describe('the dashboard', () => {
  it('asks for stills that suit the tile and answers a snapshot calmly while Blink is not set up', async () => {
    const hub = new FakeHub()
      .on('GET /api/v1/cameras', {
        cameras: [
          camera('front', 'Front', {
            still_etag: 'abc',
            last_motion: at('2026-11-19T14:30:00Z'),
            unreviewed: 3,
            still: { id: 's1', etag: 'abc', ts: at('2026-11-19T14:30:01Z'), taken_at: null, source: 'clip', width: 640, height: 360, event: 'e2', url: '/api/v1/cameras/front/still' },
          }),
        ],
        blink: 'not_configured',
      })
      .on('POST /api/v1/cameras/front/still/refresh', { status: 503, body: { error: 'blink_not_configured', detail: 'this hub has no Blink client installed', blink: 'not_configured' } });
    renderApp('/', hub, me('family')); // a snapshot is family and admin (kents_plan_v02 2.2)
    const tile = await screen.findByTestId('tile-front');
    const img = within(tile).getByRole('img');
    expect(img.getAttribute('srcset')).toContain('/api/v1/cameras/front/still?w=320&h=180&fit=cover&fmt=webp&v=abc 320w');
    expect(img.getAttribute('srcset')).toContain('w=1280&h=720');
    expect(within(tile).getByText('3 new')).toBeInTheDocument();
    expect(within(tile).getByTestId('last-event').textContent).toMatch(/00:30/);
    fireEvent.click(within(tile).getByRole('button', { name: 'Refresh snapshot' }));
    const note = await within(tile).findByText(/Snapshots come from Blink, which is not set up/);
    expect(note).toHaveAttribute('role', 'status');
    expect(screen.queryByRole('alert')).toBeNull();
  });
});
