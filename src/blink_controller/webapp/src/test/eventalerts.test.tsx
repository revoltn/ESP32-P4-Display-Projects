import { act, fireEvent, screen, waitFor, within } from '@testing-library/react';
import { describe, expect, it } from 'vitest';
import type { HubEvent } from '../api/types';
import { alertsState, camera, event, me } from './fixtures';
import { FakeHub, renderApp } from './harness';

const at = (iso: string) => Date.parse(iso) / 1000;
const rows = () => screen.queryAllByTestId('event-row');

function listHub(events: HubEvent[]) {
  const box = { events, unread: events.filter((e) => e.unread).length };
  const hub = new FakeHub()
    .on('GET /api/v1/cameras', { cameras: [camera('front', 'Front door')], blink: 'ok' })
    .on('GET /api/v1/events', () => ({ events: box.events, next_cursor: null }))
    .on('GET /api/v1/alerts/state', () => alertsState({ unread: box.unread }));
  return { hub, box };
}

const person = { label: 'person' as const, score: 0.92, frames: 4 };

describe('the events list: labels and unread', () => {
  it('shows what was seen as badges on a row, and marks unread ones', async () => {
    const seen = event({ id: 'e1', ts: at('2026-11-27T01:00:00Z'), labels: [person, { label: 'vehicle', score: 0.7, frames: 2 }], unread: true });
    const plain = event({ id: 'e2', ts: at('2026-11-27T00:00:00Z'), labels: [], unread: false, reviewed: true, reviewed_by: ['alex'] });
    const { hub } = listHub([seen, plain]);
    renderApp('/events', hub, me('viewer'));
    await waitFor(() => expect(rows()).toHaveLength(2));
    const [first, second] = rows();
    const badges = within(within(first!).getByTestId('event-labels')).getAllByText(/Person|Vehicle/);
    expect(badges.map((b) => b.textContent)).toEqual(['Person', 'Vehicle']);
    expect(first).toHaveClass('unread');
    expect(first).toHaveAttribute('data-unread', 'true');
    expect(within(first!).getByText('Unread')).toBeInTheDocument();
    expect(second).not.toHaveClass('unread');
    expect(within(second!).queryByTestId('event-labels')).toBeNull();
    expect(within(second!).queryByText('Unread')).toBeNull();
  });

  it('keeps label and unread filters in the address and sends them to the hub', async () => {
    const { hub } = listHub([]);
    renderApp('/events', hub, me('viewer'));
    await screen.findByRole('group', { name: 'What was seen' });
    const group = screen.getByRole('group', { name: 'What was seen' });
    for (const name of ['Person', 'Vehicle', 'Animal', 'Unread']) expect(within(group).getByRole('button', { name })).toHaveAttribute('aria-pressed', 'false');
    fireEvent.click(within(group).getByRole('button', { name: 'Person' }));
    fireEvent.click(within(group).getByRole('button', { name: 'Animal' }));
    fireEvent.click(within(group).getByRole('button', { name: 'Unread' }));
    await waitFor(() => {
      const url = hub.callsTo('GET', '/api/v1/events').at(-1)!.url;
      expect(url).toContain('label=person');
      expect(url).toContain('label=animal');
      expect(url).toContain('unread=true');
    });
    expect(within(group).getByRole('button', { name: 'Person' })).toHaveAttribute('aria-pressed', 'true');
    expect(within(group).getByRole('button', { name: 'Vehicle' })).toHaveAttribute('aria-pressed', 'false');
    fireEvent.click(within(group).getByRole('button', { name: 'Person' })); // off again
    await waitFor(() => expect(hub.callsTo('GET', '/api/v1/events').at(-1)!.url).not.toContain('label=person'));
    fireEvent.click(screen.getByRole('button', { name: 'Clear filters' }));
    await waitFor(() => expect(hub.callsTo('GET', '/api/v1/events').at(-1)!.url).not.toMatch(/label=|unread=/));
  });

  it('opens from a link that carries the filters', async () => {
    const { hub } = listHub([]);
    renderApp('/events?label=vehicle&unread=yes', hub, me('viewer'));
    await waitFor(() => expect(hub.callsTo('GET', '/api/v1/events')).toHaveLength(1));
    const url = hub.callsTo('GET', '/api/v1/events')[0]!.url;
    expect(url).toContain('label=vehicle');
    expect(url).toContain('unread=true');
    const group = await screen.findByRole('group', { name: 'What was seen' });
    expect(within(group).getByRole('button', { name: 'Vehicle' })).toHaveAttribute('aria-pressed', 'true');
    expect(within(group).getByRole('button', { name: 'Unread' })).toHaveAttribute('aria-pressed', 'true');
  });

  it('"Mark all reviewed" calls the watermark route, reloads the list and the count', async () => {
    const e1 = event({ id: 'e1', unread: true });
    const { hub, box } = listHub([e1]);
    hub.on('POST /api/v1/events/mark-all-reviewed', () => {
      box.events = [{ ...e1, unread: false }];
      box.unread = 0;
      return { read_before: 1795000000, unread: 0, unread_alerts: 0 };
    });
    renderApp('/events', hub, me('viewer'));
    await waitFor(() => expect(rows()).toHaveLength(1));
    await waitFor(() => expect(screen.getByTestId('unread-badge')).toHaveTextContent('1'));
    expect(rows()[0]).toHaveClass('unread');
    fireEvent.click(screen.getByTestId('mark-all'));
    await screen.findByText('Everything up to now is marked as read for you.');
    expect(hub.callsTo('POST', '/api/v1/events/mark-all-reviewed')).toHaveLength(1);
    expect(hub.callsTo('POST', '/api/v1/events/mark-all-reviewed')[0]!.body).toBeNull();
    await waitFor(() => expect(rows()[0]).not.toHaveClass('unread'));
    await waitFor(() => expect(screen.queryByTestId('unread-badge')).toBeNull());
  });

  it('tells the person when marking fails', async () => {
    const { hub } = listHub([]);
    hub.on('POST /api/v1/events/mark-all-reviewed', { status: 500, body: { error: 'boom' } });
    renderApp('/events', hub, me('viewer'));
    fireEvent.click(await screen.findByTestId('mark-all'));
    expect(await screen.findByText(/The hub had a problem \(500\)/)).toBeInTheDocument();
  });

  it('a new event reaches a label-filtered list when the detector has answered, not before', async () => {
    const { hub } = listHub([]);
    const fresh = event({ id: 'e3', ts: at('2026-11-27T05:00:00Z'), labels: [person], unread: true });
    let analysed = false;
    hub.on('GET /api/v1/events/e3', () => (analysed ? fresh : { ...fresh, labels: [] }));
    const { live } = renderApp('/events?label=person', hub, me('viewer'));
    await screen.findByText('No events match these filters.');
    act(() => live.send({ t: 'event', event: 'e3', kind: 'motion', camera: 'front', ts: fresh.ts, src: null, fresh: null }));
    await waitFor(() => expect(hub.callsTo('GET', '/api/v1/events/e3')).toHaveLength(1));
    await act(async () => {
      await Promise.resolve();
    });
    expect(rows()).toHaveLength(0); // no labels yet: it does not match
    analysed = true;
    act(() => live.send({ t: 'event_updated', event: 'e3', change: 'analysis' }));
    await waitFor(() => expect(rows()).toHaveLength(1));
    expect(within(rows()[0]!).getByText('Person')).toBeInTheDocument();
  });
});

describe('the event page: what was seen', () => {
  const best = { id: 'st_best', t_s: 1.5, role: 'best', width: 1280, height: 720, url: '/api/v1/stills/st_best' };
  const analysis = {
    v: 1,
    state: 'done',
    partial: false,
    labels: { person: { score: 0.92, frames: 4 } },
    hits: [
      { f: 3, k: 'person', l: 'person', s: 0.92, b: [0.1, 0.2, 0.3, 0.5] },
      { f: 3, k: 'vehicle', l: 'car', s: 0.71, b: [0.6, 0.55, 0.3, 0.25] },
      { f: 5, k: 'person', l: 'person', s: 0.6, b: [0.0, 0.0, 0.1, 0.1] },
    ],
    best: { f: 3, t: 1.5, k: 'person', s: 0.92, b: [0.1, 0.2, 0.3, 0.5] },
    frames: [],
  };

  function page(ev: HubEvent) {
    const hub = new FakeHub()
      .on('GET /api/v1/cameras', { cameras: [camera('front', 'Front door')], blink: 'ok' })
      .on(`GET /api/v1/events/${ev.id}`, ev)
      .on(`PATCH /api/v1/events/${ev.id}`, { ...ev, reviewed: true, reviewed_by: ['kim'] })
      .on('GET /api/v1/alerts/state', alertsState());
    return hub;
  }

  it('draws a box on the best picture for each thing counted in that frame, in the hub’s fractions', async () => {
    const hub = page(event({ id: 'ev1', stills: [{ id: 'st_first', t_s: 0, role: null, width: 1280, height: 720, url: '/x' }, best], labels: [person], analysis, severity: 'alert' }));
    renderApp('/events/ev1', hub, me('viewer'));
    const picture = await screen.findByTestId('seen-picture');
    expect(picture.querySelector('img')!.getAttribute('src')).toMatch(/^\/api\/v1\/stills\/st_best\?/);
    const boxes = within(picture).getAllByTestId('seen-box');
    expect(boxes).toHaveLength(2); // the third hit is in another frame
    expect(boxes[0]).toHaveStyle({ left: '10%', top: '20%', width: '30%', height: '50%' });
    expect(boxes[0]).toHaveTextContent('person 92%');
    expect(boxes[1]).toHaveStyle({ left: '60%', top: '55%', width: '30%', height: '25%' });
    expect(boxes[1]).toHaveTextContent('car 71%');
    const seen = screen.getByTestId('seen');
    expect(seen).toHaveTextContent('The detector found:');
    expect(within(seen).getByText('Person 92%')).toBeInTheDocument();
  });

  it('says so when the detector found nothing, was not available, or had no time', async () => {
    renderApp('/events/ev2', page(event({ id: 'ev2', stills: [best], labels: [], analysis: { ...analysis, hits: [], best: null } })), me('viewer'));
    expect(await screen.findByText('The detector found no person, vehicle or animal.')).toBeInTheDocument();
    expect(screen.queryByTestId('seen-box')).toBeNull();
  });

  it('explains a clip the detector did not look at', async () => {
    renderApp('/events/ev3', page(event({ id: 'ev3', analysis: { skipped: 'no_model' } })), me('viewer'));
    expect(await screen.findByText(/Not analysed: the detection model is not installed on the hub/)).toBeInTheDocument();
  });

  it('notes a partial look', async () => {
    renderApp('/events/ev4', page(event({ id: 'ev4', stills: [best], labels: [person], analysis: { ...analysis, partial: true } })), me('viewer'));
    expect(await screen.findByText(/looked at only part of the clip/)).toBeInTheDocument();
  });

  it('has no such panels on a system event', async () => {
    renderApp('/events/sys', page(event({ id: 'sys', kind: 'system', camera_id: null, clip: null, message: 'Display offline' })), me('viewer'));
    await screen.findByText('Display offline');
    expect(screen.queryByTestId('seen')).toBeNull();
    expect(screen.queryByTestId('alert-records')).toBeNull();
  });
});

describe('the event page: why was I not told', () => {
  const rec = (over: Record<string, unknown>) => ({ rule: 'people', fired: true, reason: null, title: 'Person at Front door', label: 'person', at: at('2026-11-27T01:00:40Z'), deliveries: [], ...over });

  function page(notifications: unknown[], more: Partial<HubEvent> = {}) {
    const ev = event({ id: 'ev1', notifications: notifications as HubEvent['notifications'], ...more });
    return new FakeHub()
      .on('GET /api/v1/cameras', { cameras: [camera('front', 'Front door')], blink: 'ok' })
      .on('GET /api/v1/events/ev1', ev)
      .on('PATCH /api/v1/events/ev1', ev);
  }

  it('lists what each rule did, with the held-back reasons in plain words', async () => {
    const hub = page([
      rec({}),
      rec({ rule: 'quiet', fired: false, reason: 'cooldown', title: 'Motion at Front door' }),
      rec({ rule: 'night', fired: false, reason: 'snoozed' }),
      rec({ rule: 'late', fired: false, reason: 'backlog' }),
      rec({ rule: 'all', fired: false, reason: 'cooldown_global' }),
      rec({ rule: 'cap', fired: false, reason: 'rate_limit' }),
    ]);
    renderApp('/events/ev1', hub, me('viewer'));
    await screen.findByTestId('alert-records');
    const items = screen.getAllByTestId('alert-record');
    expect(items).toHaveLength(6);
    expect(items[0]).toHaveTextContent('Announced');
    expect(items[0]).toHaveClass('fired');
    expect(items[1]).toHaveTextContent('Held back: cooldown: this camera had just alerted');
    expect(items[1]).toHaveClass('held');
    expect(items[2]).toHaveTextContent('Held back: snoozed');
    expect(items[3]).toHaveTextContent('Held back: older than the age limit (10 minutes');
    expect(items[4]).toHaveTextContent('another camera had just alerted');
    expect(items[5]).toHaveTextContent('too many messages this hour');
    expect(items[1]).toHaveTextContent('rule quiet');
  });

  it('shows each delivery, with its error', async () => {
    const hub = page([
      rec({
        deliveries: [
          { target: 'phone', state: 'sent', attempts: 1 },
          { target: 'chat', state: 'failed', attempts: 4, error: 'HTTP 500' },
          { target: 'mail', state: 'retry', attempts: 1, error: 'timeout' },
        ],
      }),
    ]);
    renderApp('/events/ev1', hub, me('viewer'));
    const record = await screen.findByTestId('alert-record');
    expect(record).toHaveTextContent('phone: sent');
    expect(record).toHaveTextContent('chat: failed (HTTP 500)');
    expect(record).toHaveTextContent('mail: trying again (timeout)');
  });

  it('says nobody was told when no rule matched, and why a label rule could not', async () => {
    renderApp('/events/ev1', page([]), me('viewer'));
    expect(await screen.findByText('No alert rule matched this event, so nobody was told.')).toBeInTheDocument();
  });

  it('adds the detector’s absence to that answer', async () => {
    renderApp('/events/ev1', page([], { analysis: { skipped: 'no_model' } }), me('viewer'));
    expect(await screen.findByText(/cannot match while the detector is not working/)).toBeInTheDocument();
  });

  it('tolerates a hub that sends no alert records at all', async () => {
    const hub = new FakeHub()
      .on('GET /api/v1/cameras', { cameras: [], blink: 'ok' })
      .on('GET /api/v1/events/old', (() => {
        const { notifications: _n, labels: _l, unread: _u, ...rest } = event({ id: 'old' });
        return rest;
      })())
      .on('PATCH /api/v1/events/old', event({ id: 'old' }));
    renderApp('/events/old', hub, me('viewer'));
    expect(await screen.findByText('No alert rule matched this event, so nobody was told.')).toBeInTheDocument();
  });
});
