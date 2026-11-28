import { useCallback, useEffect, useRef, useState } from 'react';
import {
  formatRemaining,
  liveEndText,
  liveSocketUrl,
  mpegtsPlayer,
  startLiveView,
  stopLiveView,
  type LivePlayer,
  type LiveViewInfo,
  type PlayerFactory,
} from '../api/liveView';
import { describeError } from '../api/endpoints';
import type { MicFactory, TalkSocketFactory } from '../api/talk';
import type { HighlightKind } from '../lib/alerts';
import { autoCloseLeftS, autoCloseText, type AutoClose } from '../lib/doorbellLive';
import { useLive } from '../state/live';
import { TalkControl } from './TalkControl';

type Phase =
  | { kind: 'asking' }
  | { kind: 'starting' }
  | { kind: 'streaming' }
  | { kind: 'over'; text: string; retryAfterS: number | null };

export interface LiveViewProps {
  cameraId: string;
  cameraName: string;
  /** The latest still, shown until the video starts. */
  poster?: string;
  /** The camera's alert highlight is on: the picture keeps its green border. */
  highlighted?: boolean;
  /** Which colour the live view's border takes while a tile highlight is on. */
  highlightKind?: HighlightKind;
  onClose: () => void;
  /**
   * Opened by a doorbell press: after limitS seconds of picture (or of a refusal on screen) onTimeUp is called,
   * unless someone used the view first (a click, tap or key inside it). Absent = an ordinary view.
   */
  autoClose?: { limitS: number; onTimeUp: () => void };
  /** Tests pass their own player, microphone and talk socket. */
  playerFactory?: PlayerFactory;
  micFactory?: MicFactory;
  talkSocketFactory?: TalkSocketFactory;
}

/**
 * Live video with sound from one camera, over the page. The camera wakes for it (battery), so it
 * never starts by itself, stops when the tab is hidden, and the hub ends it 8 s after the last
 * viewer left or at Blink's 5-minute limit.
 */
export function LiveView({ cameraId, cameraName, poster, highlighted = false, highlightKind = 'doorbell', onClose, autoClose, playerFactory = mpegtsPlayer, micFactory, talkSocketFactory }: LiveViewProps) {
  const [phase, setPhase] = useState<Phase>({ kind: 'asking' });
  const [info, setInfo] = useState<LiveViewInfo | null>(null);
  const [remaining, setRemaining] = useState<number | null>(null);
  const [muted, setMuted] = useState(false);
  const [attempt, setAttempt] = useState(0);
  const videoRef = useRef<HTMLVideoElement>(null);
  const playerRef = useRef<LivePlayer | null>(null);
  const sidRef = useRef<string | null>(null);
  const [auto, setAuto] = useState<AutoClose>({ kind: 'waiting' });
  const [autoNow, setAutoNow] = useState(() => Date.now());
  const timeUp = useRef(autoClose?.onTimeUp);
  timeUp.current = autoClose?.onTimeUp;
  const limitS = autoClose?.limitS ?? 0;

  const dropPlayer = useCallback(() => {
    playerRef.current?.destroy();
    playerRef.current = null;
  }, []);

  const finish = useCallback(
    (text: string, retryAfterS: number | null = null) => {
      dropPlayer();
      setRemaining(null);
      setPhase({ kind: 'over', text, retryAfterS });
    },
    [dropPlayer],
  );

  // Start (or join) the session, then attach the player.
  useEffect(() => {
    let cancelled = false;
    setPhase({ kind: 'asking' });
    (async () => {
      let started;
      try {
        started = await startLiveView(cameraId);
      } catch (err) {
        if (!cancelled) finish(describeError(err));
        return;
      }
      if (cancelled) {
        if (started.kind === 'started') void stopLiveView(started.info.sid);
        return;
      }
      if (started.kind === 'refused') {
        finish(started.detail, started.retryAfterS);
        return;
      }
      const live = started.info;
      sidRef.current = live.sid;
      setInfo(live);
      setRemaining(live.remaining_s);
      setPhase(live.state === 'streaming' ? { kind: 'streaming' } : { kind: 'starting' });
      const video = videoRef.current;
      if (!video) return;
      try {
        const player = await playerFactory(video, liveSocketUrl(live.ts_ws), (text) => console.warn('live player:', text));
        if (cancelled) {
          player.destroy();
          return;
        }
        playerRef.current = player;
        // Sound on: the tap that opened this view lets most browsers play sound. If one refuses,
        // play muted and offer the sound button.
        video.muted = false;
        try {
          await video.play();
        } catch {
          video.muted = true;
          setMuted(true);
          await video.play().catch(() => undefined);
        }
      } catch (err) {
        if (!cancelled) finish(describeError(err));
      }
    })();
    return () => {
      cancelled = true;
      dropPlayer();
      if (sidRef.current) void stopLiveView(sidRef.current);
      sidRef.current = null;
    };
  }, [cameraId, attempt, playerFactory, finish, dropPlayer]);

  // The hub's word on the session (every change, and every 5 s while it runs).
  useLive((signal) => {
    if (signal.t !== 'live' || signal.sid !== sidRef.current) return;
    if (signal.state === 'streaming') {
      setPhase((p) => (p.kind === 'over' ? p : { kind: 'streaming' }));
      if (typeof signal.remaining_s === 'number') setRemaining(signal.remaining_s);
    } else if (signal.state === 'ended' || signal.state === 'error') {
      sidRef.current = null;
      finish(liveEndText(signal.reason ?? '', signal.detail));
    }
  });

  // A local countdown between the hub's 5-second updates.
  useEffect(() => {
    if (phase.kind !== 'streaming') return;
    const timer = window.setInterval(() => setRemaining((r) => (r === null ? r : Math.max(0, r - 1))), 1000);
    return () => window.clearInterval(timer);
  }, [phase.kind]);

  // A doorbell-opened view: the clock starts with the picture, or with the end/refusal text, whichever comes first.
  const autoOn = autoClose !== undefined;
  useEffect(() => {
    if (!autoOn || auto.kind !== 'waiting' || (phase.kind !== 'streaming' && phase.kind !== 'over')) return;
    const from = Date.now();
    setAutoNow(from);
    setAuto({ kind: 'counting', from });
  }, [autoOn, auto.kind, phase.kind]);
  useEffect(() => {
    if (!autoOn || auto.kind !== 'counting') return;
    const tick = () => {
      const now = Date.now();
      setAutoNow(now);
      if (autoCloseLeftS(auto, limitS, now) === 0) {
        window.clearInterval(timer);
        timeUp.current?.();
      }
    };
    const timer = window.setInterval(tick, 1000);
    return () => window.clearInterval(timer);
  }, [autoOn, auto, limitS]);
  // Someone is watching: any click, tap or key inside the view keeps it open.
  const stayOpen = () => {
    if (autoOn && auto.kind !== 'staying') setAuto({ kind: 'staying' });
  };

  // A hidden tab would keep the camera awake for nobody (ha-blink-plus "Being nice").
  useEffect(() => {
    const hide = () => {
      if (document.visibilityState === 'hidden') onClose();
    };
    const key = (e: KeyboardEvent) => {
      if (e.key === 'Escape') onClose();
    };
    document.addEventListener('visibilitychange', hide);
    window.addEventListener('keydown', key);
    return () => {
      document.removeEventListener('visibilitychange', hide);
      window.removeEventListener('keydown', key);
    };
  }, [onClose]);

  const toggleSound = () => {
    const video = videoRef.current;
    if (!video) return;
    video.muted = !video.muted;
    setMuted(video.muted);
    if (!video.muted) void video.play().catch(() => undefined);
  };

  const status =
    phase.kind === 'asking'
      ? 'Asking Blink…'
      : phase.kind === 'starting'
        ? 'Waking the camera… this can take 10 to 30 seconds.'
        : phase.kind === 'streaming'
          ? remaining !== null
            ? `Live · ${formatRemaining(remaining)} left`
            : 'Live'
          : phase.text;

  return (
    <div className="liveview-backdrop" onClick={onClose}>
      <div
        className="liveview"
        role="dialog"
        aria-modal="true"
        aria-label={`Live view: ${cameraName}`}
        onClick={(e) => e.stopPropagation()}
        onPointerDownCapture={stayOpen}
        onKeyDownCapture={stayOpen}
      >
        <div className="liveview-head">
          <h2>{cameraName}</h2>
          <span className={`liveview-status${phase.kind === 'streaming' ? ' is-live' : ''}`} role="status" data-testid="live-status">
            {status}
          </span>
        </div>
        {autoOn && (
          <p className={`liveview-auto${auto.kind === 'staying' ? ' is-staying' : ''}`} data-testid="live-auto" role="status">
            {autoCloseText(auto, limitS, autoNow)}
          </p>
        )}
        <div className={`liveview-stage${highlighted ? ' liveview-hl' : ''}`} data-highlighted={highlighted ? 'true' : undefined}>
          <video ref={videoRef} poster={poster} playsInline aria-label={`Live video from ${cameraName}`} />
          {phase.kind !== 'streaming' && phase.kind !== 'over' && <div className="liveview-spinner" aria-hidden="true" />}
          {highlighted && <span className={`tile-hl-border hl-${highlightKind}`} aria-hidden="true" />}
        </div>
        <div className="liveview-actions">
          {phase.kind === 'over' ? (
            <>
              <button
                type="button"
                className="btn btn-primary"
                onClick={() => setAttempt((n) => n + 1)}
                title={phase.retryAfterS ? `The hub asks to wait about ${phase.retryAfterS} s` : undefined}
              >
                Watch again{phase.retryAfterS ? ` (wait ${phase.retryAfterS} s)` : ''}
              </button>
              <button type="button" className="btn" onClick={onClose}>
                Close
              </button>
            </>
          ) : (
            <>
              <button
                type="button"
                className={`btn${muted ? ' btn-muted' : ''}`}
                onClick={toggleSound}
                disabled={phase.kind !== 'streaming'}
                aria-pressed={muted}
                aria-label={muted ? 'Unmute sound' : 'Mute sound'}
                title={muted ? "The camera's sound is off: tap to hear it" : "Turn the camera's sound off"}
              >
                {muted ? '🔇 Muted' : '🔊 Mute'}
              </button>
              <button type="button" className="btn" onClick={onClose}>
                Stop
              </button>
            </>
          )}
        </div>
        {info?.talk && info.talk_ws && phase.kind !== 'over' && (
          <TalkControl
            talkWs={info.talk_ws}
            ready={phase.kind === 'streaming'}
            cameraId={cameraId}
            {...(micFactory ? { micFactory } : {})}
            {...(talkSocketFactory ? { socketFactory: talkSocketFactory } : {})}
          />
        )}
        {info && phase.kind !== 'over' && (
          <p className="liveview-note muted">
            Each live view wakes the camera and uses its battery. It stops when you close this, hide the tab, or after{' '}
            {Math.round(info.cap_s / 60)} minutes.
          </p>
        )}
      </div>
    </div>
  );
}
