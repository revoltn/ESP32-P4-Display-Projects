// Talk to a camera from the browser, EXPERIMENTAL (hub talk.py, technical approach 5.7).
//
// The microphone is captured with an AudioWorklet at the browser's own rate, averaged down to
// 16 kHz mono and sent as 16-bit PCM in 20 ms frames (640 bytes) on WS /api/v1/live/{sid}/talk.
// The microphone starts muted; the page sends {"t":"mic","on":true} to unmute, and frames only
// while the hub says the mic is live. The hub turns the sound into AAC for the camera, louder by the
// camera's talk loudness; its default uplink (pts90k) was heard at a Blink Video Doorbell on
// 2026-11-28. An admin may pick another uplink variant and try a loudness per unmute
// (docs/talk_uplink_research_v01.md).

import { ApiError } from './client';
import { api } from './endpoints';
import type { SocketLike } from './live';

export const PCM_RATE = 16000;
export const FRAME_SAMPLES = 320; // 20 ms
export const FRAME_BYTES = FRAME_SAMPLES * 2;

/**
 * Float samples at ``inRate`` in, 16-bit frames of ``frameSamples`` at ``outRate`` out. Each output
 * sample is the mean of the input samples it covers (a box filter, enough against aliasing for
 * speech). Self-contained on purpose: its source text is also the AudioWorklet's code.
 */
export function createDownsampler(inRate: number, outRate: number, frameSamples: number, emit: (frame: Int16Array) => void) {
  const step = inRate / outRate;
  let acc = 0;
  let count = 0;
  let pos = 0;
  let last = 0;
  let frame = new Int16Array(frameSamples);
  let filled = 0;
  return function push(input: Float32Array) {
    for (let i = 0; i < input.length; i++) {
      acc += input[i]!;
      count++;
      pos += 1;
      while (pos >= step) {
        pos -= step;
        let v = count ? acc / count : last;
        last = v;
        acc = 0;
        count = 0;
        v = v < -1 ? -1 : v > 1 ? 1 : v;
        frame[filled++] = v < 0 ? Math.round(v * 0x8000) : Math.round(v * 0x7fff);
        if (filled === frameSamples) {
          emit(frame);
          frame = new Int16Array(frameSamples);
          filled = 0;
        }
      }
    }
  };
}

export const WORKLET_NAME = 'blink-mic-capture';

/** The AudioWorklet module: the downsampler above plus a processor that posts each frame. */
export function workletSource(): string {
  return [
    `const createDownsampler = ${createDownsampler.toString()};`,
    `class BlinkMicCapture extends AudioWorkletProcessor {`,
    `  constructor() {`,
    `    super();`,
    `    const port = this.port;`,
    `    this.push = createDownsampler(sampleRate, ${PCM_RATE}, ${FRAME_SAMPLES}, (f) => port.postMessage(f.buffer, [f.buffer]));`,
    `  }`,
    `  process(inputs) {`,
    `    const ch = inputs[0] && inputs[0][0];`,
    `    if (ch) this.push(ch);`,
    `    return true;`,
    `  }`,
    `}`,
    `registerProcessor('${WORKLET_NAME}', BlinkMicCapture);`,
  ].join('\n');
}

export class MicError extends Error {
  constructor(
    readonly code: 'unsupported' | 'denied' | 'none' | 'failed',
    message: string,
  ) {
    super(message);
  }
}

export interface MicCapture {
  stop(): void;
}

export type MicFactory = (onFrame: (pcm: ArrayBuffer) => void) => Promise<MicCapture>;

/** Asks for the microphone (the browser's permission prompt) and starts capturing. */
export const browserMic: MicFactory = async (onFrame) => {
  if (!navigator.mediaDevices?.getUserMedia || typeof AudioWorkletNode === 'undefined') {
    throw new MicError('unsupported', 'This browser cannot use a microphone on this page (it needs a secure https:// address).');
  }
  let stream: MediaStream;
  try {
    // Echo cancellation keeps the camera's own sound, played by this page, out of the microphone.
    stream = await navigator.mediaDevices.getUserMedia({
      audio: { echoCancellation: true, noiseSuppression: true, autoGainControl: true, channelCount: 1 },
    });
  } catch (err) {
    const name = err instanceof DOMException ? err.name : '';
    if (name === 'NotAllowedError' || name === 'SecurityError') {
      throw new MicError(
        'denied',
        'The browser was not allowed to use the microphone. Allow it in the site settings (the icon left of the address), then try again.',
      );
    }
    if (name === 'NotFoundError' || name === 'OverconstrainedError') throw new MicError('none', 'No microphone was found.');
    throw new MicError('failed', `The microphone could not start${name ? ` (${name})` : ''}.`);
  }
  const ctx = new AudioContext();
  try {
    const url = URL.createObjectURL(new Blob([workletSource()], { type: 'text/javascript' }));
    try {
      await ctx.audioWorklet.addModule(url);
    } finally {
      URL.revokeObjectURL(url);
    }
    const source = ctx.createMediaStreamSource(stream);
    const node = new AudioWorkletNode(ctx, WORKLET_NAME, { numberOfInputs: 1, numberOfOutputs: 1, channelCount: 1, channelCountMode: 'explicit' });
    const silent = ctx.createGain(); // keeps the node pulled by the graph without playing anything
    silent.gain.value = 0;
    node.port.onmessage = (e: MessageEvent) => onFrame(e.data as ArrayBuffer);
    source.connect(node);
    node.connect(silent);
    silent.connect(ctx.destination);
    if (ctx.state === 'suspended') await ctx.resume().catch(() => undefined);
    return {
      stop() {
        node.port.onmessage = null;
        try {
          source.disconnect();
          node.disconnect();
          silent.disconnect();
        } catch {
          // already disconnected
        }
        for (const track of stream.getTracks()) track.stop();
        void ctx.close().catch(() => undefined);
      },
    };
  } catch (err) {
    for (const track of stream.getTracks()) track.stop();
    void ctx.close().catch(() => undefined);
    throw err instanceof MicError ? err : new MicError('failed', 'The microphone could not start in this browser.');
  }
};

/** One way of sending the sound to the camera (hub talk.py VARIANTS), offered to admins only. */
export interface TalkVariant {
  name: string;
  summary: string;
}

/** What the hub says on the talk socket. */
export interface TalkMessage {
  t: 'talk';
  state: 'muted' | 'arming' | 'live' | 'error';
  reason?: string;
  detail?: string;
  camera_answered?: boolean;
  /** The uplink variant in use (or, in the first message to an admin, the hub's default). */
  variant?: string;
  /** Only in the first message, and only to an admin: the variants an unmute may ask for. */
  variants?: TalkVariant[];
  /**
   * Admins only: the loudness boost in dB. In `muted` messages the camera's default (what an unmute
   * without `gain` gets); in `arming` and `live` the value in use.
   */
  gain?: number;
  /** Where `gain` came from (hub talk.resolve_gain). */
  gain_from?: GainSource;
  /** Admins only, first message: the highest gain the hub takes (24). */
  gain_max?: number;
}

export type GainSource = 'unmute' | 'camera' | 'env' | 'system';

/** The hub's range for talk loudness (config_models.TALK_GAIN_MAX_DB), when it does not say. */
export const GAIN_MAX_DB = 24;

/** Where a loudness came from, in plain words. */
export const GAIN_FROM_TEXT: Record<GainSource, string> = {
  unmute: 'your choice for that unmute',
  camera: "this camera's setting",
  env: "the hub's environment (BLINK_HUB_TALK_GAIN_DB)",
  system: 'the setting for all cameras',
};

/** The unmute or mute message; ``variant`` and ``gain`` only when an admin picked them. */
export function micMessage(on: boolean, variant?: string, gain?: number): string {
  if (!on) return JSON.stringify({ t: 'mic', on });
  return JSON.stringify({ t: 'mic', on, ...(variant ? { variant } : {}), ...(gain !== undefined ? { gain } : {}) });
}

/**
 * Store a camera's talk loudness (system.cameras[].talk_gain_db) through the usual config save:
 * read the document with its ETag, change that one field, PATCH with If-Match. The merge patch
 * replaces the whole camera list, so a save by someone else in between (412) is answered by reading
 * again and changing only this field on the fresh copy, once. Throws the ApiError otherwise.
 */
export async function saveCameraTalkGain(cameraId: string, gainDb: number | null): Promise<void> {
  for (let attempt = 0; ; attempt++) {
    const body = await api.config();
    const cams = body.config.system.cameras ?? [];
    if (!cams.some((c) => c.id === cameraId)) throw new Error('This camera is not in the settings yet, so its loudness cannot be saved.');
    const cameras = cams.map((c) => (c.id === cameraId ? { ...c, talk_gain_db: gainDb } : c));
    try {
      await api.patchConfig({ system: { cameras } }, body.etag);
      return;
    } catch (err) {
      if (attempt === 0 && err instanceof ApiError && err.status === 412) continue;
      throw err;
    }
  }
}

export function parseTalk(data: unknown): TalkMessage | null {
  if (typeof data !== 'string') return null;
  try {
    const msg = JSON.parse(data) as Partial<TalkMessage>;
    if (msg && msg.t === 'talk' && typeof msg.state === 'string') return msg as TalkMessage;
  } catch {
    // not JSON
  }
  return null;
}

export interface TalkSocketLike extends SocketLike {
  binaryType: string;
  send(data: string | ArrayBuffer): void;
}

export type TalkSocketFactory = (url: string) => TalkSocketLike;

export const browserTalkSocket: TalkSocketFactory = (url) => new WebSocket(url) as unknown as TalkSocketLike;

/** Plain words for talk refusals the hub may send without a detail. */
export function talkErrorText(reason?: string, detail?: string): string {
  if (detail) return detail;
  switch (reason) {
    case 'talk_busy':
      return 'Someone else is talking on this camera.';
    case 'talk_unavailable':
      return 'Talking to cameras is not available now.';
    default:
      return 'The microphone link to the camera failed.';
  }
}
