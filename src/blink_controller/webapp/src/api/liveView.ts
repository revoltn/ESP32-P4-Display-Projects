// Live view from a camera (hub live.py, technical approach 5.6). Not to be confused with live.ts,
// the events socket that keeps pages up to date.
//
// POST /api/v1/live starts or joins the camera's session; the page then opens ts_ws within 10 s and
// plays the MPEG-TS with mpegts.js. The session's state arrives as `live` messages on the events
// socket. Closing the socket leaves; the hub ends the session 8 s after the last viewer left.

import { ApiError, request } from './client';

export interface LiveViewInfo {
  sid: string;
  camera: string;
  camera_name: string;
  state: 'starting' | 'streaming' | 'ended' | 'error';
  reason: string;
  detail: string;
  remaining_s: number | null;
  cap_s: number;
  ts_ws: string;
  /** The hub offers talk (experimental); hide the microphone when false or missing. */
  talk?: boolean;
  talk_ws?: string;
}

export type LiveStart =
  | { kind: 'started'; info: LiveViewInfo }
  | { kind: 'refused'; reason: string; detail: string; retryAfterS: number | null };

export async function startLiveView(camera: string): Promise<LiveStart> {
  try {
    const res = await request('post', '/api/v1/live', { body: { camera } });
    return { kind: 'started', info: res.data as unknown as LiveViewInfo };
  } catch (err) {
    if (err instanceof ApiError && [404, 409, 429, 503].includes(err.status)) {
      const retry = err.body?.retry_after_s;
      return { kind: 'refused', reason: err.code, detail: err.detail, retryAfterS: typeof retry === 'number' ? retry : null };
    }
    throw err;
  }
}

export async function stopLiveView(sid: string): Promise<void> {
  try {
    await request('delete', '/api/v1/live/{sid}', { path: { sid } });
  } catch {
    // The hub ends the session by itself once the socket is gone.
  }
}

export function liveSocketUrl(path: string, loc: Pick<Location, 'protocol' | 'host'> = window.location): string {
  return `${loc.protocol === 'https:' ? 'wss' : 'ws'}://${loc.host}${path}`;
}

/** Why a session ended or failed, in words, for reasons the hub may send without a detail. */
export function liveEndText(reason: string, detail?: string | null): string {
  if (detail) return detail;
  switch (reason) {
    case 'cap':
      return 'Live view reached its 5-minute limit (Blink allows 5 minutes without a subscription).';
    case 'stopped':
      return 'Live view stopped.';
    case 'preempted':
      return 'Someone opened another camera on the same Sync Module; it does one live view at a time.';
    case 'blink_ended':
      return 'Blink ended the live view.';
    case 'no_video':
      return 'The camera sent no video within 30 seconds. It may be asleep on a weak link.';
    case 'stalled':
      return 'The video stopped arriving.';
    default:
      return `Live view ended (${reason || 'no reason given'}).`;
  }
}

export function formatRemaining(seconds: number): string {
  const s = Math.max(0, Math.floor(seconds));
  return `${Math.floor(s / 60)}:${String(s % 60).padStart(2, '0')}`;
}

/** A running player; the component only ever destroys it. */
export interface LivePlayer {
  destroy(): void;
}

export type PlayerFactory = (video: HTMLVideoElement, url: string, onError: (text: string) => void) => Promise<LivePlayer>;

/** The real player: mpegts.js over the hub's WebSocket, tuned for low delay. Loaded on first use. */
export const mpegtsPlayer: PlayerFactory = async (video, url, onError) => {
  const { default: mpegts } = await import('mpegts.js');
  if (!mpegts.isSupported()) {
    throw new Error('This browser cannot play live video (it lacks Media Source Extensions).');
  }
  const player = mpegts.createPlayer(
    { type: 'mpegts', isLive: true, url },
    {
      enableWorker: false,
      enableStashBuffer: false,
      lazyLoad: false,
      autoCleanupSourceBuffer: true,
      liveBufferLatencyChasing: true,
      liveBufferLatencyMaxLatency: 2.0,
      liveBufferLatencyMinRemain: 0.5,
    },
  );
  player.on(mpegts.Events.ERROR, (type: unknown, detail: unknown) => onError(`${String(type)}: ${String(detail)}`));
  player.attachMediaElement(video);
  player.load();
  return {
    destroy() {
      try {
        player.pause();
        player.unload();
        player.detachMediaElement();
        player.destroy();
      } catch {
        // already gone
      }
    },
  };
};
