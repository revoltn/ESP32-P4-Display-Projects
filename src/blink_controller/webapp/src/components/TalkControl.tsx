import { useCallback, useEffect, useRef, useState } from 'react';
import { liveSocketUrl } from '../api/liveView';
import {
  browserMic,
  browserTalkSocket,
  MicError,
  parseTalk,
  talkErrorText,
  type MicCapture,
  type MicFactory,
  type TalkSocketFactory,
  type TalkSocketLike,
} from '../api/talk';

type MicPhase =
  | { kind: 'off' } // not asked yet
  | { kind: 'asking' } // the browser's permission prompt, then the hub's socket
  | { kind: 'muted'; note?: string }
  | { kind: 'arming' }
  | { kind: 'live' }
  | { kind: 'failed'; text: string };

export interface TalkControlProps {
  /** The hub's talk socket path from POST /live. */
  talkWs: string;
  /** The picture is streaming: only then may the microphone go live. */
  ready: boolean;
  micFactory?: MicFactory;
  socketFactory?: TalkSocketFactory;
}

const FINAL_REASONS = new Set(['talk_busy', 'talk_unavailable', 'live_over']);

/**
 * Microphone to the camera (experimental). The first press asks the browser for the microphone and
 * connects, muted; "Unmute mic" sends sound, "Mute mic" stops it. Closing the live view releases
 * the microphone.
 */
export function TalkControl({ talkWs, ready, micFactory = browserMic, socketFactory = browserTalkSocket }: TalkControlProps) {
  const [phase, setPhase] = useState<MicPhase>({ kind: 'off' });
  const micRef = useRef<MicCapture | null>(null);
  const socketRef = useRef<TalkSocketLike | null>(null);
  const liveRef = useRef(false);
  const mountedRef = useRef(true);

  const release = useCallback(() => {
    liveRef.current = false;
    micRef.current?.stop();
    micRef.current = null;
    const socket = socketRef.current;
    socketRef.current = null;
    if (socket) {
      socket.onopen = socket.onmessage = socket.onerror = socket.onclose = null;
      try {
        socket.close(1000, 'closed');
      } catch {
        // already closed
      }
    }
  }, []);

  useEffect(() => {
    mountedRef.current = true;
    return () => {
      mountedRef.current = false;
      release();
    };
  }, [release]);

  const fail = useCallback(
    (text: string) => {
      release();
      if (mountedRef.current) setPhase({ kind: 'failed', text });
    },
    [release],
  );

  const enable = async () => {
    setPhase({ kind: 'asking' });
    let mic: MicCapture;
    try {
      mic = await micFactory((pcm) => {
        const socket = socketRef.current;
        if (liveRef.current && socket && socket.readyState === 1) socket.send(pcm);
      });
    } catch (err) {
      fail(err instanceof MicError ? err.message : 'The microphone could not start.');
      return;
    }
    if (!mountedRef.current) {
      mic.stop();
      return;
    }
    micRef.current = mic;
    let socket: TalkSocketLike;
    try {
      socket = socketFactory(liveSocketUrl(talkWs));
    } catch {
      fail('The microphone link to the camera could not open.');
      return;
    }
    socket.binaryType = 'arraybuffer';
    socketRef.current = socket;
    socket.onmessage = (ev: MessageEvent) => {
      if (socketRef.current !== socket) return;
      const msg = parseTalk(ev.data);
      if (!msg) return;
      if (msg.state === 'live') {
        liveRef.current = true;
        setPhase({ kind: 'live' });
      } else if (msg.state === 'arming') {
        liveRef.current = false;
        setPhase({ kind: 'arming' });
      } else if (msg.state === 'muted') {
        liveRef.current = false;
        setPhase(msg.reason ? { kind: 'muted', note: talkErrorText(msg.reason, msg.detail) } : { kind: 'muted' });
      } else if (msg.state === 'error') {
        liveRef.current = false;
        if (FINAL_REASONS.has(msg.reason ?? '')) fail(talkErrorText(msg.reason, msg.detail));
        else setPhase({ kind: 'muted', note: talkErrorText(msg.reason, msg.detail) });
      }
    };
    socket.onclose = () => {
      if (socketRef.current !== socket) return;
      fail('The microphone link to the camera closed.');
    };
  };

  const setMic = (on: boolean) => {
    const socket = socketRef.current;
    if (!socket || socket.readyState !== 1) return;
    if (!on) liveRef.current = false;
    socket.send(JSON.stringify({ t: 'mic', on }));
    setPhase(on ? { kind: 'arming' } : { kind: 'muted' });
  };

  const live = phase.kind === 'live';
  let button: { label: string; onClick: () => void; disabled?: boolean; pressed?: boolean };
  switch (phase.kind) {
    case 'off':
      button = { label: '🎙 Use microphone', onClick: () => void enable() };
      break;
    case 'failed':
      button = { label: '🎙 Try the microphone again', onClick: () => void enable() };
      break;
    case 'asking':
      button = { label: '🎙 Allow the microphone…', onClick: () => undefined, disabled: true };
      break;
    case 'muted':
      button = { label: '🎙 Unmute mic', onClick: () => setMic(true), disabled: !ready, pressed: false };
      break;
    case 'arming':
    case 'live':
      button = { label: '🎙 Mute mic', onClick: () => setMic(false), pressed: true };
      break;
  }

  const note =
    phase.kind === 'failed'
      ? phase.text
      : phase.kind === 'muted'
        ? (phase.note ?? (ready ? 'Microphone muted' : 'Microphone muted · it can go live once the picture shows'))
        : phase.kind === 'arming'
          ? 'Connecting the microphone to the camera…'
          : null;

  return (
    <div className="talk-control">
      <button
        type="button"
        className={`btn${live ? ' btn-mic-live' : ''}`}
        onClick={button.onClick}
        disabled={button.disabled}
        aria-pressed={button.pressed}
      >
        {button.label}
      </button>
      {live && (
        <span className="talk-live" role="status">
          ● Mic live
        </span>
      )}
      {note && (
        <span className={`talk-note${phase.kind === 'failed' ? ' is-error' : ''}`} role={phase.kind === 'failed' ? 'alert' : undefined}>
          {note}
        </span>
      )}
    </div>
  );
}
