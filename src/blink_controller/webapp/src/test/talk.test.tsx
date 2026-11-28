import { act, fireEvent, render, screen, waitFor, within } from '@testing-library/react';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { ApiError } from '../api/client';
import { browserMic, createDownsampler, MicError, workletSource, WORKLET_NAME, type MicFactory, type TalkSocketLike } from '../api/talk';
import { TalkControl } from '../components/TalkControl';
import { camera, configBody, me } from './fixtures';
import { FakeHub, renderApp } from './harness';

vi.mock('mpegts.js', () => ({
  default: {
    isSupported: () => true,
    Events: { ERROR: 'error' },
    createPlayer: () => ({
      on: () => undefined,
      attachMediaElement: () => undefined,
      load: () => undefined,
      pause: () => undefined,
      unload: () => undefined,
      detachMediaElement: () => undefined,
      destroy: () => undefined,
    }),
  },
}));

class FakeTalkSocket implements TalkSocketLike {
  static made: FakeTalkSocket[] = [];
  onopen: ((ev: Event) => void) | null = null;
  onmessage: ((ev: MessageEvent) => void) | null = null;
  onclose: ((ev: CloseEvent) => void) | null = null;
  onerror: ((ev: Event) => void) | null = null;
  readyState = 1;
  binaryType = 'blob';
  sent: (string | ArrayBuffer)[] = [];
  closed = false;
  constructor(readonly url: string) {
    FakeTalkSocket.made.push(this);
  }
  send(data: string | ArrayBuffer) {
    this.sent.push(data);
  }
  close() {
    this.closed = true;
    this.readyState = 3;
  }
  hub(msg: object) {
    act(() => this.onmessage?.({ data: JSON.stringify({ t: 'talk', ...msg }) } as MessageEvent));
  }
  texts() {
    return this.sent.filter((d): d is string => typeof d === 'string').map((d) => JSON.parse(d) as unknown);
  }
  binaries() {
    return this.sent.filter((d) => d instanceof ArrayBuffer);
  }
}

function fakeMic() {
  const mic = { onFrame: null as ((pcm: ArrayBuffer) => void) | null, stopped: 0, asked: 0 };
  const factory: MicFactory = async (onFrame) => {
    mic.asked += 1;
    mic.onFrame = onFrame;
    return {
      stop() {
        mic.stopped += 1;
      },
    };
  };
  return { mic, factory };
}

afterEach(() => {
  FakeTalkSocket.made = [];
  vi.unstubAllGlobals();
  vi.restoreAllMocks();
});

describe('the microphone control', () => {
  it('asks once, starts muted, sends sound only while the hub says live, and releases on close', async () => {
    const { mic, factory } = fakeMic();
    const view = render(
      <TalkControl talkWs="/api/v1/live/lv_1/talk" ready micFactory={factory} socketFactory={(url) => new FakeTalkSocket(url)} />,
    );
    fireEvent.click(screen.getByRole('button', { name: '🎙 Use microphone' }));
    await waitFor(() => expect(FakeTalkSocket.made).toHaveLength(1));
    const socket = FakeTalkSocket.made[0]!;
    expect(mic.asked).toBe(1);
    expect(socket.url).toMatch(/^ws:\/\/.+\/api\/v1\/live\/lv_1\/talk$/);
    expect(socket.binaryType).toBe('arraybuffer');

    socket.hub({ state: 'muted' });
    const unmute = await screen.findByRole('button', { name: '🎙 Unmute mic' });
    expect(screen.getByText('Microphone muted')).toBeInTheDocument();
    mic.onFrame!(new ArrayBuffer(640)); // muted: nothing leaves the page
    expect(socket.binaries()).toHaveLength(0);

    fireEvent.click(unmute);
    expect(socket.texts()).toEqual([{ t: 'mic', on: true }]);
    expect(screen.getByText('Connecting the microphone to the camera…')).toBeInTheDocument();
    mic.onFrame!(new ArrayBuffer(640)); // arming: still nothing
    expect(socket.binaries()).toHaveLength(0);

    socket.hub({ state: 'live', camera_answered: true });
    expect(await screen.findByRole('status')).toHaveTextContent('Mic live');
    const mute = screen.getByRole('button', { name: '🎙 Mute mic' });
    expect(mute).toHaveAttribute('aria-pressed', 'true');
    mic.onFrame!(new ArrayBuffer(640));
    mic.onFrame!(new ArrayBuffer(640));
    expect(socket.binaries()).toHaveLength(2);

    fireEvent.click(mute);
    expect(socket.texts()).toEqual([{ t: 'mic', on: true }, { t: 'mic', on: false }]);
    mic.onFrame!(new ArrayBuffer(640));
    expect(socket.binaries()).toHaveLength(2);
    expect(screen.queryByText('● Mic live')).not.toBeInTheDocument();

    view.unmount();
    expect(mic.stopped).toBe(1);
    expect(socket.closed).toBe(true);
  });

  it('offers the uplink variants only when the hub lists them (admins), and sends the pick with the unmute', async () => {
    const { factory } = fakeMic();
    render(<TalkControl talkWs="/t" ready micFactory={factory} socketFactory={(url) => new FakeTalkSocket(url)} />);
    fireEvent.click(screen.getByRole('button', { name: '🎙 Use microphone' }));
    await waitFor(() => expect(FakeTalkSocket.made).toHaveLength(1));
    const socket = FakeTalkSocket.made[0]!;
    socket.hub({
      state: 'muted',
      variant: 'pr1303',
      variants: [
        { name: 'pr1303', summary: 'the first try' },
        { name: 'pts90k', summary: 'PNS off, 90 kHz timestamps' },
      ],
    });
    const picker = await screen.findByRole('combobox', { name: /uplink variant/ });
    expect(picker).toHaveValue('pr1303');
    fireEvent.change(picker, { target: { value: 'pts90k' } });
    fireEvent.click(screen.getByRole('button', { name: '🎙 Unmute mic' }));
    expect(socket.texts()).toEqual([{ t: 'mic', on: true, variant: 'pts90k' }]);
    expect(picker).toBeDisabled();
    socket.hub({ state: 'live', camera_answered: true, variant: 'pts90k' });
    expect(await screen.findByRole('status')).toHaveTextContent('Mic live · pts90k');
    fireEvent.click(screen.getByRole('button', { name: '🎙 Mute mic' }));
    expect(socket.texts()[1]).toEqual({ t: 'mic', on: false });
    expect(picker).toBeEnabled();
  });

  it('shows no picker to a viewer (the hub sends no list) and sends no variant', async () => {
    const { factory } = fakeMic();
    render(<TalkControl talkWs="/t" ready micFactory={factory} socketFactory={(url) => new FakeTalkSocket(url)} />);
    fireEvent.click(screen.getByRole('button', { name: '🎙 Use microphone' }));
    await waitFor(() => expect(FakeTalkSocket.made).toHaveLength(1));
    FakeTalkSocket.made[0]!.hub({ state: 'muted' });
    fireEvent.click(await screen.findByRole('button', { name: '🎙 Unmute mic' }));
    expect(screen.queryByRole('combobox')).not.toBeInTheDocument();
    expect(FakeTalkSocket.made[0]!.texts()).toEqual([{ t: 'mic', on: true }]);
  });

  it('waits for the picture before the mic may go live', async () => {
    const { factory } = fakeMic();
    render(<TalkControl talkWs="/t" ready={false} micFactory={factory} socketFactory={(url) => new FakeTalkSocket(url)} />);
    fireEvent.click(screen.getByRole('button', { name: '🎙 Use microphone' }));
    await waitFor(() => expect(FakeTalkSocket.made).toHaveLength(1));
    FakeTalkSocket.made[0]!.hub({ state: 'muted' });
    expect(await screen.findByRole('button', { name: '🎙 Unmute mic' })).toBeDisabled();
    expect(screen.getByText(/once the picture shows/)).toBeInTheDocument();
  });

  it('says plainly when the browser refuses the microphone, and lets the user try again', async () => {
    const factory: MicFactory = async () => {
      throw new MicError('denied', 'The browser was not allowed to use the microphone.');
    };
    render(<TalkControl talkWs="/t" ready micFactory={factory} socketFactory={(url) => new FakeTalkSocket(url)} />);
    fireEvent.click(screen.getByRole('button', { name: '🎙 Use microphone' }));
    expect(await screen.findByRole('alert')).toHaveTextContent('not allowed to use the microphone');
    expect(screen.getByRole('button', { name: '🎙 Try the microphone again' })).toBeEnabled();
    expect(FakeTalkSocket.made).toHaveLength(0);
  });

  it('gives up with the reason when someone else is talking, releasing the microphone', async () => {
    const { mic, factory } = fakeMic();
    render(<TalkControl talkWs="/t" ready micFactory={factory} socketFactory={(url) => new FakeTalkSocket(url)} />);
    fireEvent.click(screen.getByRole('button', { name: '🎙 Use microphone' }));
    await waitFor(() => expect(FakeTalkSocket.made).toHaveLength(1));
    FakeTalkSocket.made[0]!.hub({ state: 'error', reason: 'talk_busy', detail: 'kim is already talking on this camera' });
    expect(await screen.findByRole('alert')).toHaveTextContent('kim is already talking');
    expect(mic.stopped).toBe(1);
    expect(FakeTalkSocket.made[0]!.closed).toBe(true);
  });
});

describe('talk loudness (admins)', () => {
  const ADMIN_OFFER = {
    state: 'muted',
    variant: 'pts90k',
    variants: [
      { name: 'pts90k', summary: 'heard at the doorbell' },
      { name: 'pr1303', summary: 'the first try' },
    ],
    gain: 12,
    gain_from: 'system',
    gain_max: 24,
  };

  async function connected(props: { cameraId?: string; saveGain?: (id: string, db: number) => Promise<void> } = {}) {
    const { factory } = fakeMic();
    render(<TalkControl talkWs="/t" ready micFactory={factory} socketFactory={(url) => new FakeTalkSocket(url)} {...props} />);
    fireEvent.click(screen.getByRole('button', { name: '🎙 Use microphone' }));
    await waitFor(() => expect(FakeTalkSocket.made).toHaveLength(1));
    return FakeTalkSocket.made[0]!;
  }

  it('shows the camera default, sends a tried value with the next unmute only, and says when a change applies', async () => {
    const socket = await connected({ cameraId: 'front' });
    socket.hub(ADMIN_OFFER);
    const slider = await screen.findByRole('slider', { name: 'Loudness' });
    expect(slider).toHaveValue('12');
    expect(slider).toHaveAttribute('max', '24');
    expect(screen.getByTestId('talk-gain-note')).toHaveTextContent('Default +12 dB, from the setting for all cameras. A change applies from the next unmute.');

    // Unchanged: the unmute carries no gain, so the hub uses (and logs) the camera's own.
    fireEvent.click(screen.getByRole('button', { name: '🎙 Unmute mic' }));
    expect(socket.texts()).toEqual([{ t: 'mic', on: true, variant: 'pts90k' }]);
    socket.hub({ state: 'arming', variant: 'pts90k', gain: 12, gain_from: 'system' });
    socket.hub({ state: 'live', camera_answered: true, variant: 'pts90k', gain: 12, gain_from: 'system' });
    expect(await screen.findByRole('status')).toHaveTextContent('Mic live · pts90k · +12 dB');

    // Moved while live: used from the next unmute, and the page says so.
    fireEvent.change(slider, { target: { value: '18' } });
    expect(screen.getByText('+18 dB')).toBeInTheDocument();
    expect(screen.getByTestId('talk-gain-note')).toHaveTextContent('Takes effect at the next unmute (now +12 dB).');
    fireEvent.click(screen.getByRole('button', { name: '🎙 Mute mic' }));
    socket.hub({ state: 'muted', gain: 12, gain_from: 'system' }); // the camera's default is still 12
    expect(slider).toHaveValue('18'); // the admin's try stays on the slider
    expect(screen.getByTestId('talk-gain-note')).toHaveTextContent('Tried at the next unmute, not saved.');
    fireEvent.click(screen.getByRole('button', { name: '🎙 Unmute mic' }));
    expect(socket.texts()[2]).toEqual({ t: 'mic', on: true, variant: 'pts90k', gain: 18 });
    socket.hub({ state: 'live', camera_answered: true, variant: 'pts90k', gain: 18, gain_from: 'unmute' });
    expect(await screen.findByRole('status')).toHaveTextContent('Mic live · pts90k · +18 dB');
  });

  it('shows no loudness to a viewer, and sends none', async () => {
    const socket = await connected({ cameraId: 'front' });
    socket.hub({ state: 'muted' });
    fireEvent.click(await screen.findByRole('button', { name: '🎙 Unmute mic' }));
    expect(screen.queryByRole('slider')).not.toBeInTheDocument();
    expect(screen.queryByRole('button', { name: 'Save for this camera' })).not.toBeInTheDocument();
    expect(socket.texts()).toEqual([{ t: 'mic', on: true }]);
  });

  it('saves the value for this camera through the config save, re-reading once after a 412', async () => {
    const config = configBody('A', 7, (d) => {
      d.system.cameras = [
        { ...d.system.cameras[0]!, id: 'front', talk_gain_db: null },
        { ...d.system.cameras[0]!, id: 'door', name: 'Door', talk_gain_db: 3 },
      ];
    });
    let etag = 'A';
    const hub = new FakeHub()
      .on('GET /api/v1/config', () => ({ status: 200, body: { ...config, etag }, headers: { ETag: `"${etag}"` } }))
      .on('PATCH /api/v1/config', (call) => {
        if (call.headers['If-Match'] === '"A"') {
          etag = 'B'; // someone else saved first
          return { status: 412, body: { error: 'etag_mismatch', detail: 'the configuration changed; fetch it again' } };
        }
        return { ...config, etag: 'C' };
      });
    hub.install();
    const socket = await connected({ cameraId: 'front' });
    socket.hub(ADMIN_OFFER);
    const slider = await screen.findByRole('slider', { name: 'Loudness' });
    const save = screen.getByRole('button', { name: 'Save for this camera' });
    fireEvent.change(slider, { target: { value: '15' } });
    fireEvent.click(save);
    expect(await screen.findByText('Saved: +15 dB for this camera, from the next unmute.')).toBeInTheDocument();
    const patches = hub.callsTo('PATCH', '/api/v1/config');
    expect(patches.map((p) => p.headers['If-Match'])).toEqual(['"A"', '"B"']);
    const cams = (patches[1]!.body as { system: { cameras: { id: string; talk_gain_db: number | null }[] } }).system.cameras;
    expect(cams.map((c) => [c.id, c.talk_gain_db])).toEqual([
      ['front', 15],
      ['door', 3],
    ]);
    expect(screen.getByTestId('talk-gain-note')).toHaveTextContent("Default +15 dB, from this camera's setting.");
    expect(save).toBeDisabled(); // nothing new to save
    // The next unmute needs no gain: the camera's own is now 15.
    fireEvent.click(screen.getByRole('button', { name: '🎙 Unmute mic' }));
    expect(socket.texts()).toEqual([{ t: 'mic', on: true, variant: 'pts90k' }]);
  });

  it('shows why a save failed', async () => {
    const socket = await connected({
      cameraId: 'front',
      saveGain: async () => {
        throw new ApiError(422, 'invalid_config', 'talk_gain_db: too big');
      },
    });
    socket.hub(ADMIN_OFFER);
    fireEvent.change(await screen.findByRole('slider', { name: 'Loudness' }), { target: { value: '20' } });
    fireEvent.click(screen.getByRole('button', { name: 'Save for this camera' }));
    expect(await screen.findByRole('alert')).toHaveTextContent('Not saved. The hub refused the change because some values are not valid.');
  });

  it('cannot save without knowing the camera', async () => {
    const socket = await connected();
    socket.hub(ADMIN_OFFER);
    expect(await screen.findByRole('button', { name: 'Save for this camera' })).toBeDisabled();
  });
});

describe('the browser microphone', () => {
  it('maps a refused permission to a plain message', async () => {
    vi.stubGlobal('AudioWorkletNode', class {});
    vi.stubGlobal('navigator', {
      mediaDevices: { getUserMedia: vi.fn().mockRejectedValue(new DOMException('denied', 'NotAllowedError')) },
    });
    await expect(browserMic(() => undefined)).rejects.toMatchObject({ code: 'denied' });
  });

  it('asks with echo cancellation, loads the worklet, forwards frames and stops the tracks', async () => {
    const track = { stop: vi.fn() };
    const getUserMedia = vi.fn().mockResolvedValue({ getTracks: () => [track] });
    vi.stubGlobal('navigator', { mediaDevices: { getUserMedia } });
    const nodes: { port: { onmessage: ((e: MessageEvent) => void) | null }; name: string }[] = [];
    vi.stubGlobal(
      'AudioWorkletNode',
      class {
        port = { onmessage: null as ((e: MessageEvent) => void) | null };
        name: string;
        constructor(_ctx: unknown, name: string) {
          this.name = name;
          nodes.push(this);
        }
        connect() {}
        disconnect() {}
      },
    );
    const addModule = vi.fn().mockResolvedValue(undefined);
    const close = vi.fn().mockResolvedValue(undefined);
    vi.stubGlobal(
      'AudioContext',
      class {
        state = 'running';
        destination = {};
        audioWorklet = { addModule };
        createMediaStreamSource() {
          return { connect() {}, disconnect() {} };
        }
        createGain() {
          return { gain: { value: 1 }, connect() {}, disconnect() {} };
        }
        close = close;
      },
    );
    vi.stubGlobal('URL', Object.assign(URL, { createObjectURL: vi.fn(() => 'blob:x'), revokeObjectURL: vi.fn() }));

    const frames: ArrayBuffer[] = [];
    const capture = await browserMic((pcm) => frames.push(pcm));
    expect(getUserMedia.mock.calls[0]![0].audio).toMatchObject({ echoCancellation: true, noiseSuppression: true });
    expect(addModule).toHaveBeenCalledWith('blob:x');
    expect(nodes[0]!.name).toBe(WORKLET_NAME);
    nodes[0]!.port.onmessage!({ data: new ArrayBuffer(640) } as MessageEvent);
    expect(frames).toHaveLength(1);
    capture.stop();
    expect(track.stop).toHaveBeenCalled();
    expect(close).toHaveBeenCalled();
  });
});

describe('16 kHz PCM from the browser rate', () => {
  it('averages 48 kHz down to 20 ms frames of 320 samples', () => {
    const frames: Int16Array[] = [];
    const push = createDownsampler(48000, 16000, 320, (f) => frames.push(f));
    push(new Float32Array(960).fill(0.5));
    push(new Float32Array(960).fill(-1));
    expect(frames).toHaveLength(2);
    expect(frames[0]!.length).toBe(320);
    expect(frames[0]!.every((v) => v === 16384)).toBe(true);
    expect(frames[1]!.every((v) => v === -32768)).toBe(true);
  });

  it('keeps the rate from 44.1 kHz', () => {
    let samples = 0;
    const push = createDownsampler(44100, 16000, 320, (f) => (samples += f.length));
    push(new Float32Array(44100));
    expect(Math.abs(samples - 16000)).toBeLessThanOrEqual(320);
  });

  it('builds a worklet module that registers a processor posting 640-byte frames', () => {
    const posted: ArrayBuffer[] = [];
    let registered: (new () => { process(inputs: Float32Array[][]): boolean }) | null = null;
    class Base {
      port = { postMessage: (buffer: ArrayBuffer) => posted.push(buffer) };
    }
    new Function('AudioWorkletProcessor', 'registerProcessor', 'sampleRate', workletSource())(
      Base,
      (name: string, cls: typeof registered) => {
        expect(name).toBe(WORKLET_NAME);
        registered = cls;
      },
      48000,
    );
    const Processor = registered as unknown as new () => { process(inputs: Float32Array[][]): boolean };
    const node = new Processor();
    for (let i = 0; i < 8; i++) expect(node.process([[new Float32Array(128).fill(0.1)]])).toBe(true);
    expect(posted).toHaveLength(1);
    expect(posted[0]!.byteLength).toBe(640);
    expect(node.process([])).toBe(true); // no input yet
  });
});

describe('the live view offers the microphone only when the hub does', () => {
  const SESSION = {
    sid: 'lv_1',
    camera: 'front',
    camera_name: 'Front',
    state: 'starting',
    reason: '',
    detail: '',
    remaining_s: null,
    cap_s: 300,
    ts_ws: '/api/v1/live/lv_1/ts',
    talk_ws: '/api/v1/live/lv_1/talk',
  };

  function open(talk: boolean) {
    Object.defineProperty(HTMLMediaElement.prototype, 'play', { configurable: true, value: vi.fn().mockResolvedValue(undefined) });
    Object.defineProperty(HTMLMediaElement.prototype, 'pause', { configurable: true, value: vi.fn() });
    const hub = new FakeHub()
      .on('GET /api/v1/cameras', { cameras: [camera('front', 'Front')], blink: 'ok' })
      .on('POST /api/v1/live', { status: 201, body: { ...SESSION, talk } })
      .on('DELETE /api/v1/live/lv_1', { status: 204 });
    return renderApp('/', hub, me('viewer'));
  }

  it('shows the microphone and a speaker mute that toggles', async () => {
    const { live } = open(true);
    fireEvent.click(await screen.findByRole('button', { name: 'Watch Front live' }));
    const dialog = await screen.findByRole('dialog');
    expect(await within(dialog).findByRole('button', { name: '🎙 Use microphone' })).toBeInTheDocument();
    live.send({ t: 'live', sid: 'lv_1', camera: 'front', state: 'streaming', reason: '', detail: null, remaining_s: 290 });
    const speaker = await within(dialog).findByRole('button', { name: 'Mute sound' });
    await waitFor(() => expect(speaker).toBeEnabled());
    expect(speaker).toHaveAttribute('aria-pressed', 'false');
    fireEvent.click(speaker);
    expect(within(dialog).getByRole('button', { name: 'Unmute sound' })).toHaveAttribute('aria-pressed', 'true');
  });

  it('hides it when talk is not available', async () => {
    open(false);
    fireEvent.click(await screen.findByRole('button', { name: 'Watch Front live' }));
    const dialog = await screen.findByRole('dialog');
    await within(dialog).findByRole('button', { name: 'Mute sound' });
    expect(within(dialog).queryByRole('button', { name: /microphone/ })).not.toBeInTheDocument();
  });
});
