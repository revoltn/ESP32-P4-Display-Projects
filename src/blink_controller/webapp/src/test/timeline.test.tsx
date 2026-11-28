import { act, fireEvent, screen, waitFor, within } from '@testing-library/react';
import { describe, expect, it } from 'vitest';
import type { TimelineEvent, TimelineResponse } from '../api/types';
import { camera, event, me } from './fixtures';
import { FakeHub, renderApp } from './harness';

const H = 3600;

function tl(id: string, camera: string, agoS: number, more: Partial<TimelineEvent> = {}): TimelineEvent {
  const start = Math.floor(Date.now() / 1000) - agoS;
  return { id, camera, start, end: start + 12, kind: 'motion', source: 'clip', labels: [], analysis: 'done', alert: false, title: null, thumb: true, clip: true, ...more };
}

function answer(events: TimelineEvent[], more: Partial<TimelineResponse> = {}): TimelineResponse {
  const now = Date.now() / 1000;
  return { since: now - 30 * H, until: now + 6 * H, now, timezone: 'Australia/Brisbane', cap: 5000, truncated: false, counts: {}, events, ...more };
}

const EVENTS = [
  tl('p1', 'front', 2 * H, { labels: [{ label: 'person', score: 0.91 }] }),
  tl('a1', 'front', 5 * H, { alert: true, title: 'Person at Front', labels: [{ label: 'person', score: 0.8 }] }),
  tl('g1', 'side', 3 * H),
  { ...tl('d1', 'doorbell', 8 * H, { kind: 'doorbell', source: 'push', clip: false, thumb: false, analysis: 'none' }), end: Math.floor(Date.now() / 1000) - 8 * H },
  tl('g2', 'side', 20 * H, { analysis: 'skipped' }),
];

function setup(events = EVENTS, more: Partial<TimelineResponse> = {}) {
  const hub = new FakeHub()
    .on('GET /api/v1/cameras', {
      cameras: [
        camera('front', 'Front', { order: 1 }),
        camera('side', 'Side', { order: 2 }),
        camera('hidden', 'Hidden', { order: 3, visible: false }),
        camera('doorbell', 'Doorbell', { order: 4, type: 'doorbell' }),
      ],
      blink: 'not_configured',
    })
    .on('GET /api/v1/timeline', answer(events, more))
    .on('GET /api/v1/events/p1', event({ id: 'p1', camera_id: 'front', ts: events[0]?.start ?? 0, labels: [{ label: 'person', score: 0.91, frames: 3 }], analysis: { state: 'done' } }));
  return hub;
}

const bars = () => screen.queryAllByTestId('tl-bar');
const rangeText = () => screen.getByTestId('tl-range-text').textContent ?? '';
const tracks = () => screen.getByTestId('tl-tracks');
/** The range's length in minutes, from the From and To inputs (wall time in the hub zone). */
function spanMinutes(): number {
  const v = (id: string) => Date.parse(`${(screen.getByTestId(id) as HTMLInputElement).value}:00Z`);
  return (v('tl-to') - v('tl-from')) / 60000;
}

function click(el: Element, clientX = 100) {
  fireEvent.pointerDown(el, { clientX, button: 0, pointerId: 1, pointerType: 'mouse' });
  fireEvent.pointerUp(el, { clientX, button: 0, pointerId: 1, pointerType: 'mouse' });
}

describe('the timeline page', () => {
  it('is in the navigation for viewers and draws one row per visible camera, in order, with the colour mapping', async () => {
    const hub = setup();
    renderApp('/timeline', hub, me('viewer'));
    expect(await screen.findByRole('link', { name: 'Timeline' })).toHaveClass('active');
    await waitFor(() => expect(bars()).toHaveLength(5));
    expect(screen.getByTestId('tl-zone')).toHaveTextContent('Times in Australia/Brisbane');
    const rows = Array.from(document.querySelectorAll('.tl-track')).map((t) => t.getAttribute('data-camera'));
    expect(rows).toEqual(['front', 'side', 'doorbell']); // the camera hidden in the settings has no row
    const colour = (id: string) => document.querySelector(`[data-event-id="${id}"]`)!.getAttribute('data-colour');
    expect([colour('p1'), colour('a1'), colour('g1'), colour('d1'), colour('g2')]).toEqual(['yellow', 'green', 'grey', 'blue', 'grey']);
    expect(document.querySelector('[data-event-id="d1"]')).toHaveClass('tl-marker');
    expect(screen.getByTestId('tl-count-front')).toHaveTextContent('2');
    // Names for screen readers and the legend.
    expect(screen.getByRole('button', { name: /^Person at Front, .*12 s$/ })).toBeInTheDocument();
    expect(screen.getByRole('button', { name: /^Doorbell press at Doorbell/ })).toBeInTheDocument();
    expect(screen.getByRole('button', { name: /^Movement at Side, .*not analysed$/ })).toBeInTheDocument();
    expect(screen.getByTestId('tl-legend-green')).toHaveTextContent('Alert');
    expect(screen.getByTestId('tl-legend-blue')).toHaveTextContent('Doorbell press');
    // It asked the hub for the last day with a margin: 24 h + 2 x 6 h.
    const q = new URLSearchParams(hub.callsTo('GET', '/api/v1/timeline')[0]!.url.split('?')[1]);
    expect(Number(q.get('to')) - Number(q.get('from'))).toBe(36 * H);
  });

  it('shows a hover card with the thumbnail and what was seen, and the time over empty track', async () => {
    renderApp('/timeline', setup(), me('viewer'));
    await waitFor(() => expect(bars()).toHaveLength(5));
    fireEvent.pointerMove(document.querySelector('[data-event-id="p1"]')!, { clientX: 300, clientY: 200, pointerType: 'mouse' });
    const card = await screen.findByTestId('tl-hover-card');
    expect(card).toHaveTextContent('Person at Front');
    expect(card).toHaveTextContent('Person 91%');
    expect(card.querySelector('img')!.getAttribute('src')).toBe('/api/v1/events/p1/thumb');
    fireEvent.pointerMove(screen.getByTestId('tl-track-side'), { clientX: 30, clientY: 220, pointerType: 'mouse' });
    expect(screen.queryByTestId('tl-hover-card')).toBeNull();
    expect(screen.getByTestId('tl-time-tip')).toHaveTextContent(/\d\d:\d\d:\d\d · Side/);
  });

  it('click selects: the detail panel shows the still and plays the clip inline', async () => {
    const hub = setup();
    renderApp('/timeline', hub, me('viewer'));
    await waitFor(() => expect(bars()).toHaveLength(5));
    click(document.querySelector('[data-event-id="p1"]')!);
    const detail = await screen.findByTestId('tl-detail');
    await waitFor(() => expect(within(detail).getByRole('heading', { name: 'Front' })).toBeInTheDocument());
    expect(within(detail).getByText('Person 91%')).toBeInTheDocument();
    expect(within(detail).getByTestId('tl-open-event')).toHaveAttribute('href', '/events/p1');
    expect(document.querySelector('[data-event-id="p1"]')).toHaveClass('tl-selected');
    fireEvent.click(within(detail).getByTestId('tl-play'));
    const video = within(detail).getByTestId('clip') as HTMLVideoElement;
    expect(video.getAttribute('src')).toBe('/api/v1/events/p1/clip');
    expect(video.autoplay).toBe(true);
  });

  it('a drag over the bars zooms to it; Back goes back; presets, steps and Now change the range', async () => {
    renderApp('/timeline', setup(), me('viewer'));
    await waitFor(() => expect(bars()).toHaveLength(5));
    const before = rangeText();
    const el = tracks();
    fireEvent.pointerDown(el, { clientX: 200, button: 0, pointerId: 1, pointerType: 'mouse' });
    fireEvent.pointerMove(el, { clientX: 300, pointerId: 1, pointerType: 'mouse' });
    expect(screen.getByTestId('tl-selection')).toBeInTheDocument();
    fireEvent.pointerMove(el, { clientX: 400, pointerId: 1, pointerType: 'mouse' });
    fireEvent.pointerUp(el, { clientX: 400, pointerId: 1, pointerType: 'mouse' });
    expect(screen.queryByTestId('tl-selection')).toBeNull();
    const zoomed = rangeText();
    expect(zoomed).not.toBe(before);
    // A quarter of 24 h: 6 h.
    const [a, b] = zoomed.split(' – ').map((s) => s.slice(-5));
    const minutes = (t: string) => Number(t.slice(0, 2)) * 60 + Number(t.slice(3));
    expect((minutes(b!) - minutes(a!) + 1440) % 1440).toBe(360);
    fireEvent.click(screen.getByTestId('tl-back'));
    expect(rangeText()).toBe(before);
    expect(screen.getByTestId('tl-back')).toBeDisabled();

    fireEvent.click(screen.getByRole('button', { name: '6 h' }));
    expect(screen.getByRole('button', { name: '6 h' })).toHaveAttribute('aria-pressed', 'true');
    fireEvent.click(screen.getByRole('button', { name: 'Earlier: the stretch before' }));
    expect(screen.getByRole('button', { name: '6 h' })).toHaveAttribute('aria-pressed', 'false');
    expect(screen.getByRole('checkbox', { name: 'Follow now' })).not.toBeChecked();
    fireEvent.click(screen.getByTestId('tl-now'));
    expect(screen.getByRole('checkbox', { name: 'Follow now' })).toBeChecked();
    expect(screen.getByRole('button', { name: '6 h' })).toHaveAttribute('aria-pressed', 'true');
    fireEvent.click(screen.getByRole('button', { name: 'Yesterday' }));
    expect(rangeText()).toMatch(/00:00 – 24:00$/);
  });

  it('Esc cancels a drag; Shift+drag pans; + and − zoom from the keyboard', async () => {
    renderApp('/timeline?last=6h', setup(), me('viewer'));
    await waitFor(() => expect(bars().length).toBeGreaterThan(0));
    const before = rangeText();
    const el = tracks();
    fireEvent.pointerDown(el, { clientX: 100, button: 0, pointerId: 1, pointerType: 'mouse' });
    fireEvent.pointerMove(el, { clientX: 500, pointerId: 1, pointerType: 'mouse' });
    fireEvent.keyDown(window, { key: 'Escape' });
    fireEvent.pointerUp(el, { clientX: 500, pointerId: 1, pointerType: 'mouse' });
    expect(rangeText()).toBe(before);

    fireEvent.pointerDown(el, { clientX: 400, button: 0, shiftKey: true, pointerId: 2, pointerType: 'mouse' });
    fireEvent.pointerMove(el, { clientX: 200, pointerId: 2, pointerType: 'mouse' });
    await waitFor(() => expect(rangeText()).not.toBe(before)); // a quarter of 6 h later
    fireEvent.pointerUp(el, { clientX: 200, pointerId: 2, pointerType: 'mouse' });
    expect(screen.getByTestId('tl-back')).toBeEnabled();

    el.focus();
    expect(spanMinutes()).toBe(360);
    fireEvent.keyDown(el, { key: '+' });
    expect(spanMinutes()).toBe(180);
    fireEvent.keyDown(el, { key: '-' });
    fireEvent.keyDown(el, { key: '-' });
    expect(spanMinutes()).toBe(720);
    const from = (screen.getByTestId('tl-from') as HTMLInputElement).value;
    fireEvent.keyDown(el, { key: 'ArrowRight' }); // a tenth of 12 h later
    expect((screen.getByTestId('tl-from') as HTMLInputElement).value).not.toBe(from);
    expect(spanMinutes()).toBe(720);
  });

  it('keeps the range and filters in the address; hides cameras and colours with the chips and legend', async () => {
    renderApp('/timeline?from=2026-11-28T06:00&to=2026-11-28T12:00&hide=side', setup(), me('viewer'));
    await waitFor(() => expect(screen.getByTestId('tl-range-text')).toHaveTextContent('Sat 28 Nov 06:00 – 12:00'));
    expect(screen.getByTestId('tl-from')).toHaveValue('2026-11-28T06:00');
    expect(document.querySelector('[data-camera="side"]')).toBeNull();
    expect(await screen.findByRole('button', { name: /^Side/ })).toHaveAttribute('aria-pressed', 'false');
    // Editing the dates: the To time moves, the From stays.
    fireEvent.change(screen.getByTestId('tl-to'), { target: { value: '2026-11-28T09:30' } });
    expect(screen.getByTestId('tl-range-text')).toHaveTextContent('Sat 28 Nov 06:00 – 09:30');
  });

  it('colour and "seen" filters; counts follow them', async () => {
    renderApp('/timeline', setup(), me('viewer'));
    await waitFor(() => expect(bars()).toHaveLength(5));
    fireEvent.click(screen.getByTestId('tl-legend-grey'));
    expect(bars().map((b) => b.getAttribute('data-event-id')).sort()).toEqual(['a1', 'd1', 'p1']);
    expect(screen.getByTestId('tl-legend-grey')).toHaveAttribute('aria-pressed', 'false');
    fireEvent.click(screen.getByTestId('tl-legend-grey'));
    fireEvent.click(screen.getByRole('button', { name: 'Doorbell', pressed: false }));
    expect(bars().map((b) => b.getAttribute('data-event-id'))).toEqual(['d1']);
    fireEvent.click(screen.getByRole('button', { name: 'Anything' }));
    expect(bars()).toHaveLength(5);
  });

  it('a click on empty time says what is nearest on that row and offers it', async () => {
    renderApp('/timeline', setup(), me('viewer'));
    await waitFor(() => expect(bars()).toHaveLength(5));
    // 800 px for 24 h: x 10 is about 23.7 h ago; Side's events are 20 h and 3 h ago.
    click(screen.getByTestId('tl-track-side'), 10);
    expect(await screen.findByTestId('tl-empty-time')).toHaveTextContent('Nothing on Side at this time. Nearest:');
    expect(screen.getByTestId('tl-time-marker')).toBeInTheDocument();
    fireEvent.click(screen.getByTestId('tl-near-after'));
    await waitFor(() => expect(document.querySelector('[data-event-id="g2"]')).toHaveClass('tl-selected'));
  });

  it('earlier / later across cameras and on one camera', async () => {
    const hub = setup();
    hub.on('GET /api/v1/events/a1', event({ id: 'a1', camera_id: 'front', ts: EVENTS[1]!.start }));
    hub.on('GET /api/v1/events/d1', event({ id: 'd1', camera_id: 'doorbell', kind: 'doorbell', ts: EVENTS[3]!.start, clip: null }));
    hub.on('GET /api/v1/events/g1', event({ id: 'g1', camera_id: 'side', ts: EVENTS[2]!.start }));
    hub.on('GET /api/v1/events/g2', event({ id: 'g2', camera_id: 'side', ts: EVENTS[4]!.start }));
    renderApp('/timeline', hub, me('viewer'));
    await waitFor(() => expect(bars()).toHaveLength(5));
    click(document.querySelector('[data-event-id="p1"]')!);
    await screen.findByTestId('tl-prev-all');
    fireEvent.click(screen.getByTestId('tl-prev-all')); // g1 at Side, 3 h ago
    await waitFor(() => expect(document.querySelector('[data-event-id="g1"]')).toHaveClass('tl-selected'));
    fireEvent.click(screen.getByTestId('tl-prev-camera')); // Side's earlier one: g2
    await waitFor(() => expect(document.querySelector('[data-event-id="g2"]')).toHaveClass('tl-selected'));
    fireEvent.click(screen.getByTestId('tl-next-all')); // d1, the press 8 h ago
    await waitFor(() => expect(document.querySelector('[data-event-id="d1"]')).toHaveClass('tl-selected'));
    expect(await screen.findByText(/A doorbell press has no picture of its own/)).toBeInTheDocument();
  });

  it('merges dense events into clusters that zoom in on click', async () => {
    const dense = Array.from({ length: 60 }, (_, i) => tl(`x${i}`, 'front', 10 * H + i * 20, i === 7 ? { alert: true } : {}));
    renderApp('/timeline', setup(dense), me('viewer'));
    const cluster = await screen.findByTestId('tl-cluster');
    expect(cluster).toHaveAttribute('data-colour', 'green');
    expect(cluster.getAttribute('aria-label')).toMatch(/^60 events: 1 alert, 59 nothing found/);
    fireEvent.pointerMove(cluster, { clientX: 300, clientY: 200, pointerType: 'mouse' });
    expect(screen.getByTestId('tl-hover-card')).toHaveTextContent('60 events at Front');
    const before = rangeText();
    click(cluster);
    await waitFor(() => expect(rangeText()).not.toBe(before));
    await waitFor(() => expect(screen.queryByTestId('tl-cluster')).toBeNull());
    expect(bars().length).toBeGreaterThan(20);
  });

  it('new events arrive over the socket without a reload', async () => {
    const hub = setup();
    const { live } = renderApp('/timeline', hub, me('viewer'));
    await waitFor(() => expect(bars()).toHaveLength(5));
    hub.on('GET /api/v1/timeline', answer([...EVENTS, tl('n1', 'front', 60, { labels: [{ label: 'vehicle', score: 0.7 }] })]));
    const calls = hub.callsTo('GET', '/api/v1/timeline').length;
    act(() => live.send({ t: 'event', event: 'n1', kind: 'motion', camera: 'front', ts: Math.floor(Date.now() / 1000) - 60, src: 'clip', fresh: true }));
    await waitFor(() => expect(bars()).toHaveLength(6), { timeout: 3000 });
    expect(hub.callsTo('GET', '/api/v1/timeline').length).toBe(calls + 1);
  });

  it('says when the answer was cut, when nothing is there, and when the hub fails', async () => {
    const hub = setup(EVENTS.slice(0, 2), { truncated: true });
    renderApp('/timeline', hub, me('viewer'));
    expect(await screen.findByText(/More than 5,000 events in this stretch/)).toBeInTheDocument();
    expect(screen.getByTestId('tl-not-loaded')).toBeInTheDocument();
  });

  it('empty and error states', async () => {
    const hub = setup([]);
    renderApp('/timeline', hub, me('viewer'));
    expect(await screen.findByText('No events in this range.')).toBeInTheDocument();
  });

  it('error state with a retry', async () => {
    const hub = setup();
    hub.on('GET /api/v1/timeline', { status: 500, body: { error: 'boom', detail: 'x' } });
    renderApp('/timeline', hub, me('viewer'));
    expect(await screen.findByText('Could not load the timeline.')).toBeInTheDocument();
    hub.on('GET /api/v1/timeline', answer(EVENTS));
    fireEvent.click(screen.getByRole('button', { name: 'Try again' }));
    await waitFor(() => expect(bars()).toHaveLength(5));
  });
});
