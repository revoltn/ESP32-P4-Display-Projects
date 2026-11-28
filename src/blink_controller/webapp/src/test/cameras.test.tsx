import { fireEvent, screen, waitFor, within } from '@testing-library/react';
import { describe, expect, it } from 'vitest';
import type { CameraCfg } from '../api/types';
import { DEFAULT_HIGHLIGHTS } from '../lib/cameras';
import { camera, configBody, me } from './fixtures';
import { FakeHub, renderApp } from './harness';

const TWO: CameraCfg[] = [
  { id: 'front', name: 'front', blink_name: 'front', type: 'camera', order: 1, visible: true, blink_id: '', highlights: DEFAULT_HIGHLIGHTS, talk_gain_db: null },
  { id: 'frontdoor', name: 'FrontDoor', blink_name: 'FrontDoor', type: 'camera', order: 2, visible: true, blink_id: '', highlights: DEFAULT_HIGHLIGHTS, talk_gain_db: null },
];

function setup(cams: CameraCfg[] = TWO) {
  let current = configBody('A', 7, (d) => (d.system.cameras = structuredClone(cams)));
  const hub = new FakeHub()
    .on('GET /api/v1/cameras', { cameras: cams.map((c) => camera(c.id, c.name)), blink: 'not_configured' })
    .on('GET /api/v1/config', () => ({ status: 200, body: current, headers: { ETag: `"${current.etag}"` } }));
  return {
    hub,
    setCurrent(body: ReturnType<typeof configBody>) {
      current = body;
    },
  };
}

function row(id: string): HTMLElement {
  return screen.getByTestId(`camrow-${id}`);
}

describe('Settings > Cameras', () => {
  it('is the first settings page, and renames, retypes and reorders in one save', async () => {
    const { hub } = setup();
    hub.on('PATCH /api/v1/config', (call) => configBody('B', 8, (d) => Object.assign(d.system, (call.body as { system: object }).system)));
    renderApp('/settings', hub, me('admin'));
    const name = await within(await screen.findByTestId('camrow-frontdoor')).findByLabelText('Name');
    fireEvent.change(name, { target: { value: 'Front door' } });
    fireEvent.change(within(row('frontdoor')).getByLabelText('Kind'), { target: { value: 'doorbell' } });
    fireEvent.click(within(row('frontdoor')).getByRole('button', { name: 'Move Front door up' }));

    expect(screen.getByText('3 unsaved changes')).toBeInTheDocument();
    expect(screen.getByText('Rename FrontDoor to Front door')).toBeInTheDocument();
    fireEvent.click(screen.getByTestId('save-cameras'));
    expect(await screen.findByText('Saved. The display shows the change within a few seconds.')).toBeInTheDocument();

    const [patch] = hub.callsTo('PATCH', '/api/v1/config');
    expect(patch!.headers['If-Match']).toBe('"A"');
    expect(patch!.body).toEqual({
      system: {
        cameras: [
          { id: 'frontdoor', name: 'Front door', blink_name: 'FrontDoor', type: 'doorbell', order: 1, visible: true, blink_id: '', highlights: DEFAULT_HIGHLIGHTS, talk_gain_db: null },
          { id: 'front', name: 'front', blink_name: 'front', type: 'camera', order: 2, visible: true, blink_id: '', highlights: DEFAULT_HIGHLIGHTS, talk_gain_db: null },
        ],
      },
    });
    // The Blink name is untouched, so the next clip still lands on the same camera.
  });

  it('adds a camera before its first clip, with the id the hub would give it', async () => {
    const { hub } = setup();
    hub.on('PATCH /api/v1/config', configBody('B', 8));
    renderApp('/settings', hub, me('admin'));
    await screen.findByTestId('camrow-front');
    fireEvent.change(screen.getByLabelText('Name', { selector: '#new-cam-name' }), { target: { value: 'Back yard' } });
    fireEvent.change(screen.getByLabelText('Name in the Blink app', { selector: '#new-cam-blink' }), { target: { value: 'Back Yard' } });
    fireEvent.click(screen.getByRole('button', { name: 'Add to the list' }));
    expect(screen.getByTestId('camrow-back_yard')).toBeInTheDocument();
    fireEvent.click(screen.getByTestId('save-cameras'));
    await waitFor(() => expect(hub.callsTo('PATCH', '/api/v1/config')).toHaveLength(1));
    const body = hub.callsTo('PATCH', '/api/v1/config')[0]!.body as { system: { cameras: CameraCfg[] } };
    expect(body.system.cameras.at(-1)).toEqual({ id: 'back_yard', name: 'Back yard', blink_name: 'Back Yard', type: 'camera', order: 3, visible: true, blink_id: '', highlights: DEFAULT_HIGHLIGHTS, talk_gain_db: null });
  });

  it('has a Highlights row per camera: on or off and seconds for each kind, the doorbell press only on a doorbell', async () => {
    const { hub } = setup();
    hub.on('PATCH /api/v1/config', (call) => configBody('B', 8, (d) => Object.assign(d.system, (call.body as { system: object }).system)));
    renderApp('/settings', hub, me('admin'));
    await screen.findByTestId('camrow-front');
    const hl = within(screen.getByTestId('highlights-front'));
    expect(hl.getByLabelText('Movement now highlight seconds')).toHaveValue(30);
    expect(hl.getByLabelText('New clip highlight seconds')).toHaveValue(30);
    expect(hl.queryByLabelText('Doorbell press highlight on')).toBeNull(); // not a doorbell
    fireEvent.change(within(row('frontdoor')).getByLabelText('Kind'), { target: { value: 'doorbell' } });
    expect(within(screen.getByTestId('highlights-frontdoor')).getByLabelText('Doorbell press highlight on')).toBeChecked();

    fireEvent.click(hl.getByLabelText('New clip highlight on'));
    expect(hl.getByLabelText('New clip highlight seconds')).toBeDisabled();
    fireEvent.change(hl.getByLabelText('Movement now highlight seconds'), { target: { value: '12' } });
    expect(screen.getByText('front: new clip highlight off')).toBeInTheDocument();
    expect(screen.getByText('front: movement now highlight 12 s')).toBeInTheDocument();
    fireEvent.click(screen.getByTestId('save-cameras'));
    await waitFor(() => expect(hub.callsTo('PATCH', '/api/v1/config')).toHaveLength(1));
    const body = hub.callsTo('PATCH', '/api/v1/config')[0]!.body as { system: { cameras: CameraCfg[] } };
    expect(body.system.cameras.find((c) => c.id === 'front')!.highlights).toEqual({
      doorbell: { on: true, s: 30 },
      motion: { on: true, s: 12 },
      clip: { on: false, s: 30 },
    });
  });

  it('blocks saving seconds outside 5 to 300', async () => {
    const { hub } = setup();
    renderApp('/settings', hub, me('admin'));
    await screen.findByTestId('camrow-front');
    const field = within(screen.getByTestId('highlights-front')).getByLabelText('Movement now highlight seconds');
    for (const bad of ['4', '301', '', '2.5']) {
      fireEvent.change(field, { target: { value: bad } });
      expect(within(row('front')).getByText(/Movement now: whole seconds from 5 to 300/)).toBeInTheDocument();
      expect(screen.getByTestId('save-cameras')).toBeDisabled();
    }
    fireEvent.change(field, { target: { value: '300' } });
    expect(screen.getByTestId('save-cameras')).toBeEnabled();
  });

  it('refuses a new camera whose Blink name would file clips under another camera', async () => {
    const { hub } = setup();
    renderApp('/settings', hub, me('admin'));
    await screen.findByTestId('camrow-front');
    fireEvent.change(screen.getByLabelText('Name', { selector: '#new-cam-name' }), { target: { value: 'Front Door' } });
    fireEvent.click(screen.getByRole('button', { name: 'Add to the list' }));
    expect(screen.getByText(/Clips named “Front Door” already go to FrontDoor/)).toBeInTheDocument();
    expect(screen.getByText('No unsaved changes.')).toBeInTheDocument();
  });

  it('blocks saving two cameras with the same Blink name', async () => {
    const { hub } = setup();
    renderApp('/settings', hub, me('admin'));
    const blink = await within(await screen.findByTestId('camrow-front')).findByLabelText('Name in the Blink app');
    fireEvent.change(blink, { target: { value: 'Front Door' } });
    expect(within(row('front')).getByText(/FrontDoor has the same name in the Blink app/)).toBeInTheDocument();
    expect(screen.getByTestId('save-cameras')).toBeDisabled();
  });

  it('picks the display tiles; the automatic choice is stored as an empty list', async () => {
    const { hub } = setup();
    hub.on(
      'PATCH /api/v1/config',
      configBody('B', 8, (d) => {
        d.system.cameras = structuredClone(TWO);
        d.esp_devices['display-1']!.summary_cameras = ['frontdoor'];
      }),
    );
    renderApp('/settings', hub, me('admin'));
    const tile = await within(await screen.findByTestId('camrow-front')).findByLabelText('Tile on Hall display');
    expect(tile).toBeChecked(); // empty list = every shown camera
    fireEvent.click(tile);
    expect(screen.getByText('Hall display: take off front')).toBeInTheDocument();
    fireEvent.click(screen.getByTestId('save-cameras'));
    await waitFor(() => expect(hub.callsTo('PATCH', '/api/v1/config')).toHaveLength(1));
    expect(hub.callsTo('PATCH', '/api/v1/config')[0]!.body).toEqual({ esp_devices: { 'display-1': { summary_cameras: ['frontdoor'] } } });
    // Ticking it again is the automatic choice once more: nothing left to save.
    await waitFor(() => expect(within(row('front')).getByLabelText('Tile on Hall display')).not.toBeChecked());
    fireEvent.click(within(row('front')).getByLabelText('Tile on Hall display'));
    expect(screen.getByText('1 unsaved change')).toBeInTheDocument();
  });

  it('removes a camera after asking, and hiding takes its tile away', async () => {
    const { hub } = setup();
    renderApp('/settings', hub, me('admin'));
    await screen.findByTestId('camrow-front');
    fireEvent.click(within(row('frontdoor')).getByLabelText('Show this camera'));
    expect(within(row('frontdoor')).getByLabelText('Tile on Hall display')).toBeDisabled();
    fireEvent.click(within(row('front')).getByRole('button', { name: 'Remove' }));
    expect(screen.getByText(/Its clips and events stay on the share/)).toBeInTheDocument();
    fireEvent.click(within(screen.getByRole('dialog')).getByRole('button', { name: 'Remove' }));
    expect(screen.queryByTestId('camrow-front')).not.toBeInTheDocument();
    expect(screen.getByText('Remove front')).toBeInTheDocument();
    expect(screen.getByText('Hide FrontDoor')).toBeInTheDocument();
  });

  it('when a new camera arrives while I edit, keeps my edit and adds the camera', async () => {
    const { hub, setCurrent } = setup();
    const { live } = renderApp('/settings', hub, me('admin'));
    const name = await within(await screen.findByTestId('camrow-front')).findByLabelText('Name');
    fireEvent.change(name, { target: { value: 'Driveway' } });
    setCurrent(
      configBody('B', 8, (d) => {
        d.system.cameras = [...structuredClone(TWO), { id: 'garage', name: 'garage', blink_name: 'garage', type: 'camera', order: 3, visible: true, blink_id: '', highlights: DEFAULT_HIGHLIGHTS, talk_gain_db: null }];
      }),
    );
    live.send({ t: 'config_changed', etag: 'B' });
    expect(await screen.findByTestId('camrow-garage')).toBeInTheDocument();
    expect(within(row('front')).getByLabelText('Name')).toHaveValue('Driveway');
    expect(screen.getByText(/The camera list was changed elsewhere/)).toBeInTheDocument();

    hub.on('PATCH /api/v1/config', configBody('C', 9));
    fireEvent.click(screen.getByTestId('save-cameras'));
    await waitFor(() => expect(hub.callsTo('PATCH', '/api/v1/config')).toHaveLength(1));
    const call = hub.callsTo('PATCH', '/api/v1/config')[0]!;
    expect(call.headers['If-Match']).toBe('"B"');
    expect((call.body as { system: { cameras: CameraCfg[] } }).system.cameras.map((c) => c.id)).toEqual(['front', 'frontdoor', 'garage']);
  });

  it('does not mistake the news of its own save for someone else’s change', async () => {
    const { hub, setCurrent } = setup();
    let announce: (etag: string) => void = () => undefined;
    hub.on('PATCH /api/v1/config', async (call) => {
      const saved = configBody('B', 8, (d) => Object.assign(d.system, (call.body as { system: object }).system));
      setCurrent(saved);
      announce('B'); // the hub's socket is faster than its HTTP answer
      await new Promise((r) => setTimeout(r, 30));
      return saved;
    });
    const { live } = renderApp('/settings', hub, me('admin'));
    announce = (etag) => live.send({ t: 'config_changed', etag });
    const name = await within(await screen.findByTestId('camrow-front')).findByLabelText('Name');
    fireEvent.change(name, { target: { value: 'Driveway' } });
    fireEvent.click(screen.getByTestId('save-cameras'));
    expect(await screen.findByText('Saved. The display shows the change within a few seconds.')).toBeInTheDocument();
    await new Promise((r) => setTimeout(r, 50));
    expect(screen.queryByText(/changed elsewhere/)).not.toBeInTheDocument();
    expect(screen.getByText('No unsaved changes.')).toBeInTheDocument();
  });

  it('on 412 keeps my changes and saves against the newer version', async () => {
    const { hub, setCurrent } = setup();
    hub.on('PATCH /api/v1/config', (call) =>
      call.headers['If-Match'] === '"A"'
        ? { status: 412, body: { error: 'etag_mismatch', detail: 'the configuration changed; fetch it again' } }
        : configBody('C', 9),
    );
    renderApp('/settings', hub, me('admin'));
    const name = await within(await screen.findByTestId('camrow-front')).findByLabelText('Name');
    fireEvent.change(name, { target: { value: 'Driveway' } });
    setCurrent(configBody('B', 8, (d) => (d.system.cameras = structuredClone(TWO))));
    fireEvent.click(screen.getByTestId('save-cameras'));
    expect(await screen.findByText(/Someone else saved a change first/)).toBeInTheDocument();
    expect(within(row('front')).getByLabelText('Name')).toHaveValue('Driveway');
    fireEvent.click(screen.getByTestId('save-cameras'));
    expect(await screen.findByText('Saved. The display shows the change within a few seconds.')).toBeInTheDocument();
    expect(hub.callsTo('PATCH', '/api/v1/config')[1]!.headers['If-Match']).toBe('"B"');
  });

  it('sets a camera’s own talk loudness beside its highlights, or puts it back to the value for all cameras', async () => {
    const { hub } = setup([{ ...TWO[0]!, talk_gain_db: null }, { ...TWO[1]!, talk_gain_db: 6 }]);
    hub.on('PATCH /api/v1/config', (call) => configBody('B', 8, (d) => Object.assign(d.system, (call.body as { system: object }).system)));
    renderApp('/settings', hub, me('admin'));
    const front = await screen.findByTestId('talk-gain-front');
    expect(within(front).getByText('Talk loudness')).toBeInTheDocument();
    const same = within(front).getByRole('checkbox', { name: 'front: talk loudness as all cameras' });
    const slider = within(front).getByRole('slider', { name: 'front: talk loudness in dB' });
    expect(same).toBeChecked();
    expect(within(front).getByText('As all cameras (+12 dB)')).toBeInTheDocument(); // system.live.talk_gain_db, 12 by default
    expect(slider).toBeDisabled();
    expect(slider).toHaveValue('12');
    // The second camera has its own value already.
    const door = screen.getByTestId('talk-gain-frontdoor');
    expect(within(door).getByRole('checkbox')).not.toBeChecked();
    expect(within(door).getByRole('slider')).toHaveValue('6');
    expect(within(door).getByText('+6 dB')).toBeInTheDocument();

    fireEvent.click(same);
    expect(slider).toBeEnabled();
    fireEvent.change(slider, { target: { value: '18' } });
    expect(within(front).getByText('+18 dB')).toBeInTheDocument();
    fireEvent.click(within(door).getByRole('checkbox'));
    expect(within(door).getByRole('slider')).toBeDisabled();
    expect(screen.getByText('front: talk loudness +18 dB')).toBeInTheDocument();
    expect(screen.getByText('FrontDoor: talk loudness as all cameras')).toBeInTheDocument();

    fireEvent.click(screen.getByTestId('save-cameras'));
    await waitFor(() => expect(hub.callsTo('PATCH', '/api/v1/config')).toHaveLength(1));
    const body = hub.callsTo('PATCH', '/api/v1/config')[0]!.body as { system: { cameras: CameraCfg[] } };
    expect(body.system.cameras.map((c) => [c.id, c.talk_gain_db])).toEqual([
      ['front', 18],
      ['frontdoor', null],
    ]);
  });

  it('refuses a talk loudness the hub would refuse', async () => {
    const { hub } = setup([{ ...TWO[0]!, talk_gain_db: 30 }, TWO[1]!]);
    renderApp('/settings', hub, me('admin'));
    expect(await within(await screen.findByTestId('camrow-front')).findByText('Talk loudness: whole dB from 0 to 24.')).toBeInTheDocument();
  });

  it('is for admins only; the dashboard links to it for admins', async () => {
    const { hub } = setup();
    renderApp('/', hub, me('admin'));
    expect(await screen.findByRole('link', { name: 'Rename, order, add' })).toHaveAttribute('href', '/settings');
  });
});
