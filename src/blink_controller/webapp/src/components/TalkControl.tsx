import { useCallback, useEffect, useRef, useState } from 'react';
import { describeError } from '../api/endpoints';
import { liveSocketUrl } from '../api/liveView';
import {
  browserMic,
  browserTalkSocket,
  GAIN_FROM_TEXT,
  GAIN_MAX_DB,
  micMessage,
  MicError,
  parseTalk,
  saveCameraTalkGain,
  talkErrorText,
  type GainSource,
  type MicCapture,
  type MicFactory,
  type TalkSocketFactory,
  type TalkSocketLike,
  type TalkVariant,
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
  /** The camera's id in the configuration, for "Save for this camera" (admins). */
  cameraId?: string;
  micFactory?: MicFactory;
  socketFactory?: TalkSocketFactory;
  /** Stores the camera's talk_gain_db; tests pass their own. */
  saveGain?: (cameraId: string, gainDb: number) => Promise<void>;
}

const FINAL_REASONS = new Set(['talk_busy', 'talk_unavailable', 'live_over']);

/** The hub's loudness offer (admins only). */
interface GainOffer {
  db: number;
  from: GainSource;
  max: number;
}

const signedDb = (db: number) => `+${db} dB`;

/**
 * Microphone to the camera (experimental). The first press asks the browser for the microphone and
 * connects, muted; "Unmute mic" sends sound, "Mute mic" stops it. Closing the live view releases
 * the microphone. When the hub offers uplink variants (to admins only), a picker beside the button
 * chooses the one the next unmute asks for, and a Loudness slider tries a boost for the next unmute
 * without saving it; "Save for this camera" stores it as the camera's talk_gain_db.
 */
export function TalkControl({
  talkWs,
  ready,
  cameraId,
  micFactory = browserMic,
  socketFactory = browserTalkSocket,
  saveGain = saveCameraTalkGain,
}: TalkControlProps) {
  const [phase, setPhase] = useState<MicPhase>({ kind: 'off' });
  const [variants, setVariants] = useState<TalkVariant[] | null>(null);
  const [variant, setVariant] = useState('');
  const [inUse, setInUse] = useState('');
  const [offer, setOffer] = useState<GainOffer | null>(null);
  const [gain, setGain] = useState(0);
  const [gainInUse, setGainInUse] = useState<number | null>(null);
  const [saving, setSaving] = useState(false);
  const [saveNote, setSaveNote] = useState<{ ok: boolean; text: string } | null>(null);
  const touchedRef = useRef(false); // the admin moved the slider: it no longer follows the hub's default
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
      if (Array.isArray(msg.variants) && msg.variants.length) {
        setVariants(msg.variants);
        setVariant((v) => v || msg.variant || msg.variants![0]!.name);
      }
      if (typeof msg.gain === 'number' && msg.gain_from) {
        const db = msg.gain;
        if (msg.state === 'live' || msg.state === 'arming') {
          setGainInUse(db);
        } else if (msg.state === 'muted') {
          // The camera's default for an unmute without a choice; the slider follows it until moved.
          setOffer((o) => ({ db, from: msg.gain_from!, max: msg.gain_max ?? o?.max ?? GAIN_MAX_DB }));
          if (!touchedRef.current) setGain(db);
        }
      }
      if (msg.variant && (msg.state === 'live' || msg.state === 'arming')) setInUse(msg.variant);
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
    // The loudness goes with the unmute only when it differs from the camera's default, so the hub's
    // log says where the value in use came from.
    const tried = offer && gain !== offer.db ? gain : undefined;
    socket.send(micMessage(on, variants ? variant : undefined, tried));
    setPhase(on ? { kind: 'arming' } : { kind: 'muted' });
  };

  const saveForCamera = async () => {
    if (!cameraId || saving) return;
    const db = gain;
    setSaving(true);
    setSaveNote(null);
    try {
      await saveGain(cameraId, db);
      if (!mountedRef.current) return;
      touchedRef.current = false;
      setOffer((o) => (o ? { ...o, db, from: 'camera' } : o));
      setSaveNote({ ok: true, text: `Saved: ${signedDb(db)} for this camera, from the next unmute.` });
    } catch (err) {
      if (mountedRef.current) setSaveNote({ ok: false, text: `Not saved. ${describeError(err)}` });
    } finally {
      if (mountedRef.current) setSaving(false);
    }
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
      {variants && (
        <select
          className="talk-variant"
          aria-label="Talk uplink variant (admin, experimental)"
          title={variants.find((v) => v.name === variant)?.summary}
          value={variant}
          onChange={(e) => setVariant(e.target.value)}
          disabled={phase.kind === 'arming' || phase.kind === 'live'}
        >
          {variants.map((v) => (
            <option key={v.name} value={v.name}>
              {v.name}
            </option>
          ))}
        </select>
      )}
      {live && (
        <span className="talk-live" role="status">
          ● Mic live{variants && inUse ? ` · ${inUse}` : ''}
          {offer && gainInUse !== null ? ` · ${signedDb(gainInUse)}` : ''}
        </span>
      )}
      {note && (
        <span className={`talk-note${phase.kind === 'failed' ? ' is-error' : ''}`} role={phase.kind === 'failed' ? 'alert' : undefined}>
          {note}
        </span>
      )}
      {variants && offer && (
        <div className="talk-gain" role="group" aria-label="Talk loudness (admin)" data-testid="talk-gain">
          <label htmlFor="talk-gain-slider">Loudness</label>
          <input
            id="talk-gain-slider"
            type="range"
            min={0}
            max={offer.max}
            step={1}
            value={gain}
            aria-valuetext={signedDb(gain)}
            onChange={(e) => {
              touchedRef.current = true;
              setSaveNote(null);
              setGain(Number(e.target.value));
            }}
          />
          <span className="talk-gain-value" aria-hidden="true">
            {signedDb(gain)}
          </span>
          <button
            type="button"
            className="btn btn-small"
            onClick={() => void saveForCamera()}
            disabled={!cameraId || saving || (offer.from === 'camera' && gain === offer.db)}
            title={cameraId ? undefined : 'This view does not know which camera it is'}
          >
            {saving ? 'Saving…' : 'Save for this camera'}
          </button>
          <span className="talk-note" data-testid="talk-gain-note">
            {gainNote(phase.kind === 'live' || phase.kind === 'arming', gain, gainInUse, offer)}
          </span>
          {saveNote && (
            <span className={`talk-note${saveNote.ok ? '' : ' is-error'}`} role={saveNote.ok ? 'status' : 'alert'}>
              {saveNote.text}
            </span>
          )}
        </div>
      )}
    </div>
  );
}

/** What the loudness row says: the default and where it came from, and when a change applies. */
function gainNote(unmuted: boolean, gain: number, inUse: number | null, offer: GainOffer): string {
  const base = `Default ${signedDb(offer.db)}, from ${GAIN_FROM_TEXT[offer.from]}.`;
  if (unmuted && inUse !== null && gain !== inUse) return `Takes effect at the next unmute (now ${signedDb(inUse)}). ${base}`;
  if (gain !== offer.db) return `Tried at the next unmute, not saved. ${base}`;
  return `${base} A change applies from the next unmute.`;
}
