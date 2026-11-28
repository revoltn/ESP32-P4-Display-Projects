import { fireEvent, screen, waitFor, within } from '@testing-library/react';
import { describe, expect, it } from 'vitest';
import { camera, event, me } from './fixtures';
import { FakeHub, renderApp } from './harness';

const system = {
  hub: { version: '0.1.0', started_at: '2026-11-20T00:00:00Z', uptime_s: 3600, python: '3.12.9', ffmpeg: '7.1', ffprobe: '7.1' },
  time: { now: 1795000000, utc: '', local: '', timezone: 'Australia/Brisbane', tz_posix: 'AEST-10' },
  share: { network_path: null, total_bytes: 1e12, free_bytes: 5e11, library_bytes: 3e6, cap_bytes: 200 * 1024 ** 3, clips: 10, events: 10, last_clip_at: null, last_sweep: null },
  ingest: { partial: 0, rejected: 0, stills_failed: 0 },
  pipeline: { queued: 0, processed: 10, stages: ['stills'] },
  blink: { state: 'not_configured', caps: { snapshot: false, live: false, talk: false, arm: false } },
  devices: [],
  config: { version: 3, etag: 'abc', rejection: null },
  sockets: { devices: 0, web: 1 },
};

function hub(): FakeHub {
  return new FakeHub()
    .on('GET /api/v1/cameras', { cameras: [camera('front', 'Front')], blink: 'not_configured' })
    .on('GET /api/v1/events/ev1', event({ id: 'ev1' }))
    .on('GET /api/v1/system', system)
    .on('GET /api/v1/events', { events: [], next_cursor: null })
    .on('POST /api/v1/blink/login/start', { status: 503, body: { error: 'blink_not_configured', detail: 'this hub has no Blink client installed', blink: 'not_configured' } });
}

describe('viewers see no admin controls', () => {
  it('has no Settings in the navigation and shows the role', async () => {
    renderApp('/', hub(), me('viewer'));
    expect(await screen.findByRole('heading', { name: 'Cameras' })).toBeInTheDocument();
    const nav = screen.getByRole('navigation', { name: 'Main' });
    expect(within(nav).queryByRole('link', { name: /Settings/ })).toBeNull();
    expect(within(nav).getByRole('link', { name: /Events/ })).toBeInTheDocument();
    expect(screen.getByTestId('role')).toHaveTextContent('viewer');
  });

  it('may review an event but sees no pin or delete', async () => {
    const h = hub().on('PATCH /api/v1/events/ev1', (c) => event({ id: 'ev1', reviewed: true, reviewed_by: (c.body as { reviewed: boolean }).reviewed ? ['kim'] : [] }));
    renderApp('/events/ev1', h, me('viewer'));
    expect(await screen.findByTestId('review')).toBeInTheDocument();
    expect(screen.queryByTestId('pin')).toBeNull();
    expect(screen.queryByTestId('delete')).toBeNull();
  });
});

describe('opening an event reviews it', () => {
  function reviewHub() {
    let reviewedBy: string[] = [];
    const h = hub()
      .on('GET /api/v1/events/ev1', () => event({ id: 'ev1', reviewed: reviewedBy.length > 0, reviewed_by: reviewedBy }))
      .on('PATCH /api/v1/events/ev1', (c) => {
        reviewedBy = (c.body as { reviewed: boolean }).reviewed ? ['kim'] : [];
        return event({ id: 'ev1', reviewed: reviewedBy.length > 0, reviewed_by: reviewedBy });
      });
    return h;
  }

  it('marks it reviewed on open, once', async () => {
    const h = reviewHub();
    renderApp('/events/ev1', h, me('viewer'));
    await waitFor(() => expect(screen.getByTestId('review')).toHaveTextContent('Mark as new'));
    const patches = h.callsTo('PATCH', '/api/v1/events/ev1');
    expect(patches).toHaveLength(1);
    expect(patches[0]!.body).toEqual({ reviewed: true });
  });

  it('"Mark as new" undoes it and is not overridden while the page is open', async () => {
    const h = reviewHub();
    renderApp('/events/ev1', h, me('viewer'));
    const button = await screen.findByText('Mark as new');
    fireEvent.click(button);
    await waitFor(() => expect(screen.getByTestId('review')).toHaveTextContent('Mark reviewed'));
    const patches = h.callsTo('PATCH', '/api/v1/events/ev1');
    expect(patches.map((p) => p.body)).toEqual([{ reviewed: true }, { reviewed: false }]);
  });

  it('does not patch an event the user already reviewed', async () => {
    const h = hub()
      .on('GET /api/v1/events/ev1', event({ id: 'ev1', reviewed: true, reviewed_by: ['kim'] }))
      .on('PATCH /api/v1/events/ev1', event({ id: 'ev1' }));
    renderApp('/events/ev1', h, me('viewer'));
    expect(await screen.findByTestId('review')).toHaveTextContent('Mark as new');
    expect(h.callsTo('PATCH', '/api/v1/events/ev1')).toHaveLength(0);
  });

  it('sees the system page without clean-up or Blink sign-in', async () => {
    renderApp('/system', hub(), me('viewer'));
    expect(await screen.findByRole('heading', { name: 'Blink' })).toBeInTheDocument();
    expect(screen.getByText(/no Blink client yet/)).toBeInTheDocument();
    expect(screen.queryByRole('button', { name: /clean-up/i })).toBeNull();
    expect(screen.queryByTestId('blink-signin')).toBeNull();
  });

  it('is told that settings are for admins', async () => {
    renderApp('/settings', hub(), me('viewer'));
    expect(await screen.findByText(/Settings are for admins/)).toBeInTheDocument();
  });
});

describe('admins see everything', () => {
  it('has Settings in the navigation', async () => {
    renderApp('/', hub(), me('admin'));
    await screen.findByRole('heading', { name: 'Cameras' });
    expect(within(screen.getByRole('navigation', { name: 'Main' })).getByRole('link', { name: /Settings/ })).toBeInTheDocument();
  });

  it('can pin and delete', async () => {
    renderApp('/events/ev1', hub(), me('admin'));
    expect(await screen.findByTestId('pin')).toHaveTextContent('Pin');
    expect(screen.getByTestId('delete')).toBeInTheDocument();
  });

  it('gets a calm answer when starting a Blink sign-in on a hub without Blink', async () => {
    const h = hub();
    renderApp('/system', h, me('admin'));
    const start = await screen.findByRole('button', { name: 'Start sign-in' });
    expect(screen.getByRole('button', { name: /clean-up/i })).toBeInTheDocument();
    fireEvent.click(start);
    const note = await screen.findByText(/Sign-in is not possible yet/);
    expect(note.closest('[role]')).toHaveAttribute('role', 'status'); // not an error alert
    expect(h.callsTo('POST', '/api/v1/blink/login/start')).toHaveLength(1);
    // Nothing went anywhere but the hub.
    expect(h.calls.every((c) => c.url.startsWith('/api/v1/'))).toBe(true);
  });
});

describe('a refused login', () => {
  it('explains in plain words instead of showing the app', async () => {
    renderApp('/', hub(), { status: 403, body: { error: 'no_role', detail: 'this account has no role here' } });
    expect(await screen.findByText('No access')).toBeInTheDocument();
    expect(screen.getByText(/no role on this hub/)).toBeInTheDocument();
    expect(screen.queryByRole('navigation', { name: 'Main' })).toBeNull();
  });

  it('says when the proxy sent no identity', async () => {
    renderApp('/', hub(), { status: 401, body: { error: 'no_identity' } });
    await waitFor(() => expect(screen.getByText('Not signed in')).toBeInTheDocument());
  });
});
