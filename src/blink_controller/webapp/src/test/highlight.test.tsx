/// <reference types="node" />
import { readFileSync } from 'node:fs';
import { resolve } from 'node:path';
import { act, fireEvent, screen, waitFor, within } from '@testing-library/react';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import type { Camera, HubMessage } from '../api/types';
import { alertsState, camera, me } from './fixtures';
import { FakeHub, FakeLive, renderApp } from './harness';

const START = Date.parse('2026-11-28T02:00:00Z');
const nowS = () => Math.floor(Date.now() / 1000);

function alertMsg(over: Record<string, unknown> = {}): HubMessage {
  return { t: 'alert', camera: 'front', kind: 'motion', ts: nowS(), event: 'ev9', label: 'person', title: 'Person at Front door', still: null, etag: null, rule: 'p', ...over } as HubMessage;
}

function hubWith(cams: Camera[]): FakeHub {
  return new FakeHub()
    .on('GET /api/v1/cameras', () => ({ cameras: cams, blink: 'ok' }))
    .on('GET /api/v1/alerts/state', alertsState());
}

const front = () => screen.getByTestId('tile-front');
const door = () => screen.getByTestId('tile-door');

async function ready(live: FakeLive) {
  await screen.findByTestId('tile-front');
  return live;
}

function send(live: FakeLive, msg: HubMessage) {
  act(() => live.send(msg));
}

async function advance(ms: number) {
  await act(async () => {
    vi.advanceTimersByTime(ms);
  });
}

const CAMS = () => [camera('front', 'Front door'), camera('door', 'Doorbell', { type: 'doorbell' })];

beforeEach(() => {
  vi.useFakeTimers({ shouldAdvanceTime: true });
  vi.setSystemTime(START);
});
afterEach(() => {
  vi.useRealTimers();
  vi.restoreAllMocks();
});

function motionMsg(over: Record<string, unknown> = {}): HubMessage {
  return { t: 'motion', camera: 'front', ts: nowS(), ...over } as HubMessage;
}

function clipEvent(over: Record<string, unknown> = {}): HubMessage {
  return { t: 'event', event: 'evc1', kind: 'motion', camera: 'front', ts: nowS() - 15, src: 'clip', fresh: true, ...over } as HubMessage;
}

describe('immediate movement (a motion push) on the dashboard', () => {
  it('puts a quiet green border on that tile with the note Movement and its age, no bell, no toast', async () => {
    const { live } = renderApp('/', hubWith(CAMS()), me('viewer'));
    await ready(live);
    send(live, motionMsg());
    const t = front();
    expect(t).toHaveAttribute('data-highlight', 'motion');
    const border = within(t).getByTestId('tile-hl-border');
    expect(border).toHaveClass('hl-motion');
    expect(within(t).getByTestId('tile-hl-pill')).toHaveTextContent('Movement');
    expect(within(t).getByTestId('tile-hl-pill')).toHaveTextContent('now');
    expect(within(t).getByText('Movement at Front door')).toBeInTheDocument();
    expect(within(t).queryByTestId('tile-hl-bell')).toBeNull();
    expect(door()).not.toHaveAttribute('data-highlight');
    expect(document.querySelector('.toast')).toBeNull(); // no banner, no sound path: nothing is announced
  });

  it('lasts 30 s, and a repeated push restarts the 30 s', async () => {
    const { live } = renderApp('/', hubWith(CAMS()), me('viewer'));
    await ready(live);
    send(live, motionMsg());
    await advance(20_000);
    send(live, motionMsg({ ts: nowS() }));
    await advance(20_000); // 40 s after the first, 20 s after the second
    expect(within(front()).getByTestId('tile-hl-border')).toBeInTheDocument();
    await advance(11_000);
    expect(within(front()).queryByTestId('tile-hl-border')).toBeNull();
    expect(front()).not.toHaveAttribute('data-highlight');
  });

  it('follows the camera’s own settings from the camera list: seconds, and off', async () => {
    const cams = [
      camera('front', 'Front door', { hl: { bell_s: 0, mov_s: 10, clip_s: 30 } }),
      camera('door', 'Doorbell', { type: 'doorbell', hl: { bell_s: 30, mov_s: 0, clip_s: 30 } }),
    ];
    const hub = hubWith(cams);
    const { live } = renderApp('/', hub, me('viewer')); // a viewer: the config is not readable, the camera list is
    await ready(live);
    await waitFor(() => expect(hub.callsTo('GET', '/api/v1/cameras').length).toBeGreaterThan(0));
    await act(async () => {
      await Promise.resolve();
    });
    send(live, motionMsg());
    send(live, motionMsg({ camera: 'door' }));
    expect(door()).not.toHaveAttribute('data-highlight'); // movement is switched off for this camera
    await advance(9000);
    expect(within(front()).getByTestId('tile-hl-border')).toBeInTheDocument();
    await advance(2000);
    expect(within(front()).queryByTestId('tile-hl-border')).toBeNull();
  });

  it('never replaces a doorbell press that is on', async () => {
    const { live } = renderApp('/', hubWith(CAMS()), me('viewer'));
    await ready(live);
    send(live, { t: 'doorbell', camera: 'door', ts: nowS() } as HubMessage);
    send(live, motionMsg({ camera: 'door' }));
    expect(door()).toHaveAttribute('data-highlight', 'doorbell');
    send(live, motionMsg({ camera: 'front' }));
    expect(front()).toHaveAttribute('data-highlight', 'motion');
    send(live, clipEvent({ camera: 'door', event: 'evx' }));
    expect(door()).toHaveAttribute('data-highlight', 'doorbell'); // still the press, not the yellow
  });
});

describe('a fresh clip from the queue on the dashboard', () => {
  it('puts a quiet light yellow border on that tile with the note Clip · Movement', async () => {
    const { live } = renderApp('/', hubWith(CAMS()), me('viewer'));
    await ready(live);
    send(live, clipEvent());
    const t = front();
    expect(t).toHaveAttribute('data-highlight', 'clip');
    expect(within(t).getByTestId('tile-hl-border')).toHaveClass('hl-clip');
    expect(within(t).getByTestId('tile-hl-pill')).toHaveTextContent('Clip · Movement');
    expect(within(t).getByText('A new clip with movement from Front door')).toBeInTheDocument();
    expect(within(t).queryByTestId('tile-hl-bell')).toBeNull();
    expect(document.querySelector('.toast')).toBeNull(); // quiet: an event alone announces nothing
    await advance(29_000);
    expect(within(front()).getByTestId('tile-hl-border')).toBeInTheDocument();
    await advance(2000);
    expect(within(front()).queryByTestId('tile-hl-border')).toBeNull();
  });

  it('is not shown for a backlog clip, a press recorded from push, or a clip the hub did not call fresh', async () => {
    const { live } = renderApp('/', hubWith(CAMS()), me('viewer'));
    await ready(live);
    send(live, clipEvent({ fresh: undefined }));
    send(live, clipEvent({ event: 'e2', src: 'push', kind: 'doorbell', camera: 'door' }));
    send(live, clipEvent({ event: 'e3', fresh: false }));
    expect(front()).not.toHaveAttribute('data-highlight');
    expect(door()).not.toHaveAttribute('data-highlight');
  });

  it('is not shown for events loaded from history when the page opens', async () => {
    const cams = [camera('front', 'Front door', { last_motion: nowS() - 5, last_alert: { event: 'ev1', ts: nowS() - 20, label: 'person', title: 'Person at Front door' } })];
    const { live } = renderApp('/', hubWith(cams), me('viewer'));
    await ready(live);
    await act(async () => {
      await Promise.resolve();
    });
    expect(front()).not.toHaveAttribute('data-highlight');
    expect(within(front()).queryByTestId('tile-hl-border')).toBeNull();
  });

  it('is replaced by the green of movement, never the other way round', async () => {
    const { live } = renderApp('/', hubWith(CAMS()), me('viewer'));
    await ready(live);
    send(live, clipEvent());
    send(live, motionMsg());
    expect(front()).toHaveAttribute('data-highlight', 'motion');
    expect(within(front()).getByTestId('tile-hl-border')).toHaveClass('hl-motion');
    send(live, clipEvent({ event: 'evc2' }));
    expect(front()).toHaveAttribute('data-highlight', 'motion');
  });

  it('a rule-matched alert for the clip keeps the yellow, adds its words and restarts the 30 s, with the usual toast', async () => {
    const { live } = renderApp('/', hubWith(CAMS()), me('viewer'));
    await ready(live);
    send(live, clipEvent());
    await advance(20_000);
    send(live, alertMsg({ event: 'evc1' }));
    const t = front();
    expect(t).toHaveAttribute('data-highlight', 'clip');
    expect(within(t).getByTestId('tile-hl-border')).toHaveClass('hl-clip');
    expect(within(t).getByTestId('tile-hl-pill')).toHaveTextContent('Person');
    expect(document.querySelector('.toast')).not.toBeNull(); // alerts announce exactly as before
    await advance(25_000);
    expect(within(front()).getByTestId('tile-hl-border')).toBeInTheDocument(); // 45 s after the clip, 25 s after the alert
  });

  it('a stale rule alert marks nothing', async () => {
    const { live } = renderApp('/', hubWith(CAMS()), me('viewer'));
    await ready(live);
    send(live, alertMsg({ ts: nowS() - 600 }));
    expect(front()).not.toHaveAttribute('data-highlight');
  });

  it('a camera whose clip highlight is off shows nothing', async () => {
    const cams = [camera('front', 'Front door', { hl: { bell_s: 0, mov_s: 30, clip_s: 0 } })];
    const hub = hubWith(cams);
    const { live } = renderApp('/', hub, me('viewer'));
    await ready(live);
    await waitFor(() => expect(hub.callsTo('GET', '/api/v1/cameras').length).toBeGreaterThan(0));
    await act(async () => {
      await Promise.resolve();
    });
    send(live, clipEvent());
    expect(front()).not.toHaveAttribute('data-highlight');
  });
});

describe('a doorbell press on the dashboard', () => {
  it('shows the border and the bell for a press the hub heard through Blink push (the message carries the press event)', async () => {
    const { live } = renderApp('/', hubWith(CAMS()), me('viewer'));
    await ready(live);
    // What hub/blink_hub/push.py publishes: DoorbellMsg with the event it recorded, then, if a rule matches, the alert for it.
    send(live, { t: 'doorbell', camera: 'door', ts: nowS() - 2, event: 'ev_push1' } as HubMessage);
    expect(door()).toHaveAttribute('data-highlight', 'doorbell');
    expect(within(door()).getByTestId('tile-hl-border')).not.toHaveClass('hl-clip');
    expect(within(door()).getByTestId('tile-hl-bell')).toHaveAccessibleName(/Doorbell pressed/);
    expect(front()).not.toHaveAttribute('data-highlight');
    // The alert for the same press does not start a second one: still one bell, one border.
    send(live, alertMsg({ camera: 'door', kind: 'doorbell', event: 'ev_push1', label: null, title: 'Doorbell at Doorbell' }));
    expect(within(door()).getAllByTestId('tile-hl-bell')).toHaveLength(1);
    expect(within(door()).getAllByTestId('tile-hl-border')).toHaveLength(1);
  });

  it('adds a round bell at the top right with a name, and keeps it for 30 seconds', async () => {
    const { live } = renderApp('/', hubWith(CAMS()), me('viewer'));
    await ready(live);
    send(live, { t: 'doorbell', camera: 'door', ts: nowS() } as HubMessage);
    const t = door();
    expect(t).toHaveAttribute('data-highlight', 'doorbell');
    expect(within(t).getByTestId('tile-hl-border')).toBeInTheDocument();
    const bell = within(t).getByTestId('tile-hl-bell');
    expect(bell).toHaveAccessibleName(/Doorbell pressed/);
    expect(within(t).getByText('Doorbell pressed at Doorbell')).toBeInTheDocument();
    expect(within(t).queryByTestId('tile-hl-pill')).toBeNull(); // the bell says it
    await advance(29_000);
    expect(within(door()).getByTestId('tile-hl-bell')).toBeInTheDocument();
    await advance(2000);
    expect(within(door()).queryByTestId('tile-hl-bell')).toBeNull();
  });

  it('uses the doorbell seconds of that camera', async () => {
    const cams = [camera('door', 'Doorbell', { type: 'doorbell', hl: { bell_s: 90, mov_s: 30, clip_s: 30 } })];
    const hub = hubWith(cams);
    const { live } = renderApp('/', hub, me('viewer'));
    await screen.findByTestId('tile-door');
    await waitFor(() => expect(hub.callsTo('GET', '/api/v1/cameras').length).toBeGreaterThan(0));
    await act(async () => {
      await Promise.resolve();
    });
    send(live, { t: 'doorbell', camera: 'door', ts: nowS() } as HubMessage);
    await advance(80_000);
    expect(within(door()).getByTestId('tile-hl-bell')).toBeInTheDocument();
    await advance(11_000);
    expect(within(door()).queryByTestId('tile-hl-bell')).toBeNull();
  });

  it('a press switched off for that camera shows nothing', async () => {
    const cams = [camera('door', 'Doorbell', { type: 'doorbell', hl: { bell_s: 0, mov_s: 30, clip_s: 30 } })];
    const hub = hubWith(cams);
    const { live } = renderApp('/', hub, me('viewer'));
    await screen.findByTestId('tile-door');
    await waitFor(() => expect(hub.callsTo('GET', '/api/v1/cameras').length).toBeGreaterThan(0));
    await act(async () => {
      await Promise.resolve();
    });
    send(live, { t: 'doorbell', camera: 'door', ts: nowS() } as HubMessage);
    expect(door()).not.toHaveAttribute('data-highlight');
  });

  it('a doorbell alert with a label keeps the bell and has no note', async () => {
    const { live } = renderApp('/', hubWith(CAMS()), me('viewer'));
    await ready(live);
    send(live, alertMsg({ camera: 'door', kind: 'doorbell', event: 'evd', title: 'Person at Doorbell' }));
    expect(within(door()).getByTestId('tile-hl-bell')).toBeInTheDocument();
    expect(within(door()).queryByTestId('tile-hl-pill')).toBeNull();
  });

  it('is not taken away by movement or a clip on the doorbell camera', async () => {
    const { live } = renderApp('/', hubWith(CAMS()), me('viewer'));
    await ready(live);
    send(live, { t: 'doorbell', camera: 'door', ts: nowS() } as HubMessage);
    send(live, alertMsg({ camera: 'door', event: 'evc' }));
    send(live, motionMsg({ camera: 'door' }));
    send(live, clipEvent({ camera: 'door', event: 'evc3' }));
    expect(within(door()).getByTestId('tile-hl-bell')).toBeInTheDocument();
    expect(door()).toHaveAttribute('data-highlight', 'doorbell');
  });
});

describe('ending it by hand', () => {
  async function withHighlight() {
    const hub = hubWith(CAMS());
    const r = renderApp('/', hub, me('family')); // family: the tile's snapshot button is the thing clicked
    await ready(r.live);
    send(r.live, motionMsg());
    expect(within(front()).getByTestId('tile-hl-border')).toBeInTheDocument();
    return { ...r, hub };
  }

  it('a click on the tile clears it, and it does not come back with the next camera refresh', async () => {
    const { live } = await withHighlight();
    fireEvent.click(within(front()).getByRole('button', { name: 'Refresh snapshot' }));
    expect(within(front()).queryByTestId('tile-hl-border')).toBeNull();
    send(live, { t: 'still', camera: 'front', etag: 'e' } as HubMessage);
    await advance(500);
    await act(async () => {
      await Promise.resolve();
    });
    expect(within(front()).queryByTestId('tile-hl-border')).toBeNull();
  });

  async function viaEventsLink(hub: FakeHub) {
    hub.on('GET /api/v1/events', { events: [], next_cursor: null });
    fireEvent.click(within(front()).getByRole('link', { name: 'Events from Front door' }));
    await screen.findByRole('heading', { name: 'Events' });
    fireEvent.click(within(screen.getByRole('navigation', { name: 'Main' })).getByRole('link', { name: 'Cameras' }));
    await screen.findByTestId('tile-front');
  }

  it('a click on its Events link clears it', async () => {
    const { hub } = await withHighlight();
    await viaEventsLink(hub);
    expect(within(front()).queryByTestId('tile-hl-border')).toBeNull();
  });

  it('newer movement shows it again', async () => {
    const { live, hub } = await withHighlight();
    await viaEventsLink(hub);
    send(live, motionMsg({ ts: nowS() + 5 }));
    expect(within(front()).getByTestId('tile-hl-border')).toBeInTheDocument();
  });
});

describe('live view', () => {
  it('keeps the border on its picture while the highlight is active, in the highlight’s colour', async () => {
    const hub = hubWith(CAMS()).on('POST /api/v1/live', { status: 503, body: { error: 'blink_not_configured', detail: 'no Blink', blink: 'not_configured' } });
    const { live } = renderApp('/', hub, me('viewer'));
    await ready(live);
    fireEvent.click(within(front()).getByRole('button', { name: 'Live' }));
    const stage = await waitFor(() => {
      const el = document.querySelector('.liveview-stage');
      expect(el).not.toBeNull();
      return el as HTMLElement;
    });
    expect(stage).not.toHaveAttribute('data-highlighted');
    send(live, clipEvent());
    await waitFor(() => expect(stage).toHaveAttribute('data-highlighted', 'true'));
    expect(stage.querySelector('.tile-hl-border.hl-clip')).not.toBeNull();
    // Using the live view does not end the highlight.
    fireEvent.click(screen.getByRole('button', { name: /Close|Stop/ }));
    expect(within(front()).getByTestId('tile-hl-border')).toBeInTheDocument();
  });
});

describe('Armed and Disarmed', () => {
  it('shows what Blink says, and nothing when it is not known', async () => {
    const cams = [
      camera('front', 'Front door', { armed: true }),
      camera('door', 'Doorbell', { armed: false }),
      camera('yard', 'Yard', { armed: null }),
    ];
    const { live } = renderApp('/', hubWith(cams), me('viewer'));
    await ready(live);
    expect(within(front()).getByText('Armed')).toBeInTheDocument();
    expect(within(door()).getByText('Disarmed')).toBeInTheDocument();
    const yard = screen.getByTestId('tile-yard');
    expect(within(yard).queryByText('Armed')).toBeNull();
    expect(within(yard).queryByText('Disarmed')).toBeNull();
  });
});

describe('the style rules the highlight depends on', () => {
  const css = readFileSync(resolve(process.cwd(), 'src', 'styles.css'), 'utf8');
  const rule = (selector: string) => {
    const m = new RegExp(`(?:^|\\n)${selector.replace(/[.*+?^${}()|[\]\\]/g, '\\$&')}\\s*\\{([^}]*)\\}`).exec(css);
    return m?.[1] ?? '';
  };

  it('the overlays take no pointer events, so the picture stays clickable', () => {
    for (const sel of ['.tile-hl-border', '.tile-hl-bell', '.tile-hl-pill']) expect(rule(sel), sel).toMatch(/pointer-events:\s*none/);
  });

  it('the border is 6 px in the ok green, inside the tile; a fresh clip’s is the light yellow', () => {
    expect(rule('.tile-hl-border')).toMatch(/inset:\s*0/);
    expect(rule('.tile-hl-border')).toMatch(/border:\s*6px solid var\(--ok\)/);
    expect(rule('.tile-hl-border.hl-clip')).toMatch(/border-color:\s*var\(--hl-yellow\)/);
    expect(css).toMatch(/--hl-yellow:\s*#f2e27a/i);
  });

  it('the note is at most 45 % of the tile, top left; the bell is top right', () => {
    expect(rule('.tile-hl-pill')).toMatch(/max-width:\s*45%/);
    expect(rule('.tile-hl-pill')).toMatch(/top:\s*12px/);
    expect(rule('.tile-hl-pill')).toMatch(/left:\s*12px/);
    expect(rule('.tile-hl-bell')).toMatch(/right:\s*12px/);
  });

  it('the bell pulses only when the person has not asked for reduced motion, and toasts do not slide then', () => {
    expect(rule('.tile-hl-bell')).not.toMatch(/animation/);
    expect(css).toMatch(/@media \(prefers-reduced-motion: no-preference\)\s*\{\s*\.tile-hl-bell\s*\{\s*animation:/);
    expect(css).toMatch(/@media \(prefers-reduced-motion: reduce\)\s*\{\s*\.toast\s*\{\s*animation:\s*none/);
  });
});
