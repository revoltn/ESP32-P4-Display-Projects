import { fireEvent, screen, waitFor, within } from '@testing-library/react';
import { describe, expect, it } from 'vitest';
import type { BlinkDescription } from '../api/types';
import { camera, me } from './fixtures';
import { FakeHub, renderApp } from './harness';

const CALLBACK = 'https://applinks.blink.com/signin/callback';

function systemWith(blink: BlinkDescription) {
  return {
    hub: { version: '0.1.0', started_at: '2026-11-20T00:00:00Z', uptime_s: 3600, python: '3.12.9', ffmpeg: '7.1', ffprobe: '7.1' },
    time: { now: 1795000000, utc: '', local: '', timezone: 'Australia/Brisbane', tz_posix: 'AEST-10' },
    share: { network_path: null, total_bytes: 1e12, free_bytes: 5e11, library_bytes: 3e6, cap_bytes: 1e11, clips: 1, events: 1, last_clip_at: null, last_sweep: null },
    ingest: { partial: 0, rejected: 0, stills_failed: 0 },
    pipeline: { queued: 0, processed: 1, stages: ['stills'] },
    blink,
    devices: [],
    config: { version: 3, etag: 'abc', rejection: null },
    sockets: { devices: 0, web: 1 },
  };
}

const CAPS_OFF = { snapshot: false, live: false, talk: false, arm: false };

function setup(initial: BlinkDescription) {
  let blink = initial;
  const hub = new FakeHub()
    .on('GET /api/v1/cameras', { cameras: [camera('front', 'Front')], blink: initial.state })
    .on('GET /api/v1/events', { events: [], next_cursor: null })
    .on('GET /api/v1/system', () => systemWith(blink));
  return {
    hub,
    set(next: BlinkDescription) {
      blink = next;
    },
  };
}

describe('Blink sign-in on the System page', () => {
  it('signs in, then asks for and checks the PIN Blink wants', async () => {
    const { hub, set } = setup({ state: 'needs_login', caps: CAPS_OFF, signed_in: false, verification: null });
    const pinWanted: BlinkDescription = { state: 'needs_login', caps: CAPS_OFF, signed_in: true, verification: 'client' };
    hub
      .on('POST /api/v1/blink/login/start', { url: 'https://api.oauth.blink.com/oauth/v2/authorize?state=s1', expires_in_s: 900 })
      .on('POST /api/v1/blink/login/complete', () => {
        set(pinWanted);
        return pinWanted;
      })
      .on('POST /api/v1/blink/pin/send', pinWanted)
      .on('POST /api/v1/blink/pin', (call) => {
        if ((call.body as { pin: string }).pin !== '123456') return { status: 400, body: { error: 'bad_pin', detail: 'Blink did not accept that PIN.' } };
        const ok: BlinkDescription = {
          state: 'ok', caps: { ...CAPS_OFF, snapshot: true }, signed_in: true, verification: null,
          cameras: [{ name: 'Front Door', kind: 'doorbell', online: true, battery: 'ok' }],
          sync_modules: [{ name: 'Hallway', online: true, local_storage: 'active' }],
        };
        set(ok);
        return ok;
      });
    renderApp('/system', hub, me('admin'));
    expect(await screen.findByText(/not signed in to Blink yet/)).toBeInTheDocument();

    fireEvent.click(screen.getByRole('button', { name: 'Start sign-in' }));
    expect(await screen.findByRole('link', { name: "Open Blink's sign-in page" })).toHaveAttribute('href', 'https://api.oauth.blink.com/oauth/v2/authorize?state=s1');
    fireEvent.change(screen.getByPlaceholderText('Address after sign-in'), { target: { value: `${CALLBACK}?code=c&state=s1` } });
    fireEvent.click(screen.getByRole('button', { name: 'Finish sign-in' }));
    expect(await screen.findByText('Signed in. Blink now wants a PIN: see below.')).toBeInTheDocument();

    const pin = await screen.findByTestId('blink-pin');
    fireEvent.click(within(pin).getByRole('button', { name: 'Send me the PIN' }));
    expect(await within(pin).findByText(/Blink is sending the PIN/)).toBeInTheDocument();
    fireEvent.change(within(pin).getByPlaceholderText('123456'), { target: { value: '000000' } });
    fireEvent.click(within(pin).getByRole('button', { name: 'Confirm PIN' }));
    expect(await within(pin).findByText('Blink did not accept that PIN.')).toBeInTheDocument();
    fireEvent.change(within(pin).getByPlaceholderText('123456'), { target: { value: '123456' } });
    fireEvent.click(within(pin).getByRole('button', { name: 'Confirm PIN' }));

    await waitFor(() => expect(screen.queryByTestId('blink-pin')).toBeNull());
    expect(await screen.findByTestId('blink-cameras')).toHaveTextContent('Front Door');
    expect(screen.getByRole('button', { name: 'Sign out of Blink' })).toBeInTheDocument();
    expect(hub.calls.every((c) => c.url.startsWith('/api/v1/'))).toBe(true); // only the hub, never Blink
  });

  it('shows the hub’s plain answer to a wrong paste', async () => {
    const { hub } = setup({ state: 'needs_login', caps: CAPS_OFF, signed_in: false, verification: null });
    hub
      .on('POST /api/v1/blink/login/start', { url: 'https://api.oauth.blink.com/oauth/v2/authorize?state=s1' })
      .on('POST /api/v1/blink/login/complete', { status: 400, body: { error: 'bad_callback', detail: `That is not the address Blink's page ended on.` } });
    renderApp('/system', hub, me('admin'));
    fireEvent.click(await screen.findByRole('button', { name: 'Start sign-in' }));
    await screen.findByRole('link', { name: "Open Blink's sign-in page" });
    fireEvent.change(screen.getByPlaceholderText('Address after sign-in'), { target: { value: 'https://example.com/' } });
    fireEvent.click(screen.getByRole('button', { name: 'Finish sign-in' }));
    expect(await screen.findByText(/That is not the address Blink's page ended on/)).toBeInTheDocument();
  });

  it('signs out after asking', async () => {
    const { hub, set } = setup({
      state: 'ok', caps: { ...CAPS_OFF, snapshot: true }, signed_in: true, verification: null,
      cameras: [{ name: 'Driveway', kind: 'camera', online: false, battery: 'low' }],
    });
    hub.on('POST /api/v1/blink/logout', () => {
      const out: BlinkDescription = { state: 'needs_login', caps: CAPS_OFF, signed_in: false, verification: null };
      set(out);
      return out;
    });
    renderApp('/system', hub, me('admin'));
    expect(await screen.findByTestId('blink-cameras')).toHaveTextContent(/Driveway.*offline.*battery low/);
    fireEvent.click(screen.getByRole('button', { name: 'Sign out of Blink' }));
    fireEvent.click(within(screen.getByRole('dialog')).getByRole('button', { name: 'Sign out' }));
    expect(await screen.findByText(/not signed in to Blink yet/)).toBeInTheDocument();
    expect(hub.callsTo('POST', '/api/v1/blink/logout')).toHaveLength(1);
  });
});
