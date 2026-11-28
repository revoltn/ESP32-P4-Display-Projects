// Alerts as the page sees them: the unread count (nav badge and page title), toasts, the dashboard
// tile highlight, the alert sound and the optional desktop notification, and the notice that
// the sign-in ran out (so alerts never stop silently), and the page's one live view (which camera, and
// whether a doorbell press opened it: lib/doorbellLive.ts). It listens to the one socket through
// useLive; the hub's messages are hints and /alerts/state is the truth for the counts.

import { createContext, useCallback, useContext, useEffect, useMemo, useReducer, useRef, useState, type ReactNode } from 'react';
import { useNavigate } from 'react-router';
import { ApiError } from '../api/client';
import { api } from '../api/endpoints';
import type { AlertsState } from '../api/types';
import { chime as sharedChime, DESKTOP_KEY, readPref, SOUND_KEY, writePref, type Chime } from '../lib/chime';
import { AUTO_LIVE_KEY, autoOpenSkip } from '../lib/doorbellLive';
import { checkTitle } from '../lib/health';
import {
  DEFAULT_HL,
  EMPTY_HIGHLIGHTS,
  highlightReducer,
  isActive,
  toastFromHealth,
  toastFromMessage,
  type AlertLike,
  toastHeadline,
  toastReducer,
  looksSignedOut,
  type CameraHl,
  type Highlight,
  type Toast,
} from '../lib/alerts';
import { useLive, useLiveStatus } from './live';

export type DesktopPermission = 'unsupported' | 'default' | 'granted' | 'denied';

/** The one live view on the page (components/LiveHost.tsx shows it over whatever page is open). */
export interface LiveRequest {
  /** New for every view, so a view for another press starts afresh. */
  seq: number;
  camera: string;
  /** Opened by a doorbell press (this browser's auto-open): it closes by itself unless someone uses it. */
  byDoorbell: boolean;
}

export interface AlertsValue {
  /** The last /alerts/state, null until it loads (or when the hub is older than N1a). */
  state: AlertsState | null;
  /** Unread events with severity alert, for this user. */
  unread: number;
  refresh: () => void;
  toasts: Toast[];
  dismissToast: (id: string) => void;
  /** The tile highlight of a camera while it is active, else undefined. `nowMs` ticks while any is. */
  highlight: (camera: string) => Highlight | undefined;
  nowMs: number;
  clearHighlight: (camera: string) => void;
  sound: { on: boolean; unlocked: boolean; setOn: (on: boolean) => void; enable: () => Promise<void>; test: () => void };
  desktop: { permission: DesktopPermission; on: boolean; setOn: (on: boolean) => Promise<void> };
  /** Live view: a tile, a toast's Watch live, or a doorbell press (when autoLive is on) opens it; one at a time. */
  live: { request: LiveRequest | null; open: (camera: string) => void; close: () => void };
  /** This browser's "Open live view when the doorbell is pressed" (default off). */
  autoLive: { on: boolean; setOn: (on: boolean) => void };
  signedOut: boolean;
}

const NO_OP = () => undefined;
const INERT: AlertsValue = {
  state: null,
  unread: 0,
  refresh: NO_OP,
  toasts: [],
  dismissToast: NO_OP,
  highlight: () => undefined,
  nowMs: 0,
  clearHighlight: NO_OP,
  sound: { on: false, unlocked: false, setOn: NO_OP, enable: async () => undefined, test: NO_OP },
  desktop: { permission: 'unsupported', on: false, setOn: async () => undefined },
  live: { request: null, open: NO_OP, close: NO_OP },
  autoLive: { on: false, setOn: NO_OP },
  signedOut: false,
};

const AlertsContext = createContext<AlertsValue>(INERT);

export function useAlerts(): AlertsValue {
  return useContext(AlertsContext);
}

/** The highlight of one camera, if active now. */
export function useHighlight(camera: string): { highlight: Highlight | undefined; nowMs: number } {
  const { highlight, nowMs } = useContext(AlertsContext);
  return { highlight: highlight(camera), nowMs };
}

interface NotificationLike {
  permission: DesktopPermission | string;
  requestPermission(): Promise<string>;
}
type NotificationCtor = (new (title: string, options?: { body?: string; tag?: string }) => { onclick: null | (() => void); close(): void }) & NotificationLike;

function notificationApi(): NotificationCtor | null {
  const n = (window as unknown as { Notification?: NotificationCtor }).Notification;
  return n ?? null;
}

function permissionNow(): DesktopPermission {
  const n = notificationApi();
  if (!n) return 'unsupported';
  const p = n.permission;
  return p === 'granted' || p === 'denied' ? p : 'default';
}

export interface AlertsProviderProps {
  children: ReactNode;
  /** Tests pass their own (with a fake AudioContext). */
  chime?: Chime;
}

const SEEN_MS = 60_000;
const TICK_MS = 10_000;

export function AlertsProvider({ children, chime = sharedChime }: AlertsProviderProps) {
  const navigate = useNavigate();
  const status = useLiveStatus();
  const [state, setState] = useState<AlertsState | null>(null);
  const [toasts, dispatchToasts] = useReducer(toastReducer, []);
  const [hl, dispatchHl] = useReducer(highlightReducer, EMPTY_HIGHLIGHTS);
  const [nowMs, setNowMs] = useState(() => Date.now());
  const [soundOn, setSoundOnState] = useState(() => readPref(SOUND_KEY) !== 'off');
  const [unlocked, setUnlocked] = useState(false);
  const [desktopOn, setDesktopOnState] = useState(() => readPref(DESKTOP_KEY) === 'on');
  const [permission, setPermission] = useState<DesktopPermission>(permissionNow);
  const [signedOut, setSignedOut] = useState(false);
  const [autoLiveOn, setAutoLiveState] = useState(() => readPref(AUTO_LIVE_KEY) === 'on');
  const [liveReq, setLiveReq] = useState<LiveRequest | null>(null);

  const soundOnRef = useRef(soundOn);
  soundOnRef.current = soundOn;
  const desktopRef = useRef({ on: desktopOn, permission });
  desktopRef.current = { on: desktopOn, permission };
  const autoLiveRef = useRef(autoLiveOn);
  autoLiveRef.current = autoLiveOn;
  // Also set at once by open/close, so two messages in one tick see the view the first one opened.
  const liveReqRef = useRef(liveReq);
  liveReqRef.current = liveReq;
  const liveSeq = useRef(0);
  // Each camera's highlight seconds, from the camera list every viewer may read (Settings, Cameras).
  const cameraHl = useRef(new Map<string, CameraHl>());
  const hlFor = (camera: string): CameraHl => cameraHl.current.get(camera) ?? DEFAULT_HL;
  const seen = useRef(new Map<string, number>());
  const lastDoorbell = useRef(new Map<string, number>());
  const mounted = useRef(true);
  useEffect(() => {
    mounted.current = true;
    return () => {
      mounted.current = false;
    };
  }, []);

  // ---- /alerts/state ------------------------------------------------------------------------------

  const inFlight = useRef<AbortController | null>(null);
  const fetchState = useCallback(() => {
    inFlight.current?.abort();
    const ctrl = new AbortController();
    inFlight.current = ctrl;
    api.alertsState(ctrl.signal).then(
      (next) => {
        if (ctrl.signal.aborted || !mounted.current) return;
        setState(next);
        setSignedOut(false);
      },
      (err: unknown) => {
        if (ctrl.signal.aborted || !mounted.current) return;
        // A hub older than N1a has no such route: the page works without the counts.
        if (err instanceof ApiError && err.status === 401) setSignedOut(true);
      },
    );
  }, []);
  const refreshTimer = useRef<ReturnType<typeof setTimeout> | null>(null);
  const refresh = useCallback(() => {
    if (refreshTimer.current) clearTimeout(refreshTimer.current);
    refreshTimer.current = setTimeout(() => {
      refreshTimer.current = null;
      fetchState();
    }, 300);
  }, [fetchState]);
  useEffect(
    () => () => {
      if (refreshTimer.current) clearTimeout(refreshTimer.current);
      inFlight.current?.abort();
    },
    [],
  );

  useEffect(() => {
    fetchState();
  }, [fetchState]);

  // Back on the page: the count may have moved while it was hidden.
  useEffect(() => {
    const again = () => {
      if (document.visibilityState === 'visible') refresh();
    };
    document.addEventListener('visibilitychange', again);
    window.addEventListener('focus', again);
    return () => {
      document.removeEventListener('visibilitychange', again);
      window.removeEventListener('focus', again);
    };
  }, [refresh]);

  // ---- the highlight settings: seconds per camera and kind (0 = off), readable by every viewer ----------

  const loadCameraHl = useCallback(() => {
    api.cameras().then(
      (body) => {
        if (!mounted.current) return;
        const next = new Map<string, CameraHl>();
        for (const cam of body.cameras) if (cam.hl) next.set(cam.id, cam.hl);
        cameraHl.current = next;
      },
      () => undefined,
    );
  }, []);
  useEffect(() => {
    loadCameraHl();
  }, [loadCameraHl]);

  // ---- live view: one at a time, over whatever page is open ----------------------------------------------

  const openLive = useCallback((camera: string, byDoorbell: boolean) => {
    const cur = liveReqRef.current;
    // The same camera again keeps its session; asking for it by hand makes a doorbell-opened view an ordinary one.
    const next: LiveRequest = cur && cur.camera === camera ? { ...cur, byDoorbell: cur.byDoorbell && byDoorbell } : { seq: ++liveSeq.current, camera, byDoorbell };
    liveReqRef.current = next;
    setLiveReq(next);
  }, []);
  const openLiveByHand = useCallback((camera: string) => openLive(camera, false), [openLive]);
  const closeLive = useCallback(() => {
    liveReqRef.current = null;
    setLiveReq(null);
  }, []);
  const setAutoLive = useCallback((on: boolean) => {
    setAutoLiveState(on);
    writePref(AUTO_LIVE_KEY, on ? 'on' : 'off');
  }, []);

  // ---- messages -----------------------------------------------------------------------------------------

  const announce = useCallback(
    (msg: AlertLike) => {
      const now = Date.now();
      const toast = toastFromMessage(msg, now);
      for (const [k, at] of seen.current) if (now - at > SEEN_MS) seen.current.delete(k);
      const repeat = seen.current.has(toast.id);
      seen.current.set(toast.id, now);
      // A bare doorbell message and the alert for the same press are one announcement.
      const doorbellAgain = toast.kind === 'doorbell' && now - (lastDoorbell.current.get(toast.camera) ?? -Infinity) < 30_000;
      if (toast.kind === 'doorbell') lastDoorbell.current.set(toast.camera, now);
      dispatchToasts({ type: 'push', toast });
      // A press may open its live view: only when this browser asked for it, the page is in view, nothing is
      // live yet, and it is a fresh press. A hidden tab gets the toast and the sound only. The hub may refuse
      // (rest time, opens per hour); the view then says why, like a tap on the tile.
      if (toast.kind === 'doorbell') {
        const skip = autoOpenSkip({
          on: autoLiveRef.current,
          visible: document.visibilityState === 'visible',
          liveOpen: liveReqRef.current !== null,
          repeat: repeat || doorbellAgain,
          tsS: msg.ts,
          nowMs: now,
        });
        if (skip === null) openLive(msg.camera, true);
      }
      if (msg.t === 'alert') dispatchHl({ type: 'alert', msg, now, hl: hlFor(msg.camera) });
      else dispatchHl({ type: 'doorbell', msg, now, hl: hlFor(msg.camera) });
      if (!repeat && !doorbellAgain) {
        if (soundOnRef.current) chime.play(toast.kind === 'doorbell' ? 'doorbell' : 'alert');
        const d = desktopRef.current;
        const n = notificationApi();
        const away = document.hidden || !document.hasFocus();
        if (n && d.on && d.permission === 'granted' && away) {
          try {
            const note = new n(toastHeadline(toast, toast.camera), { body: toast.label ? `${toast.label} · ${toast.camera}` : toast.camera, tag: toast.id });
            note.onclick = () => {
              window.focus();
              if (toast.event) navigate(`/events/${encodeURIComponent(toast.event)}`);
              note.close();
            };
          } catch {
            // some browsers only allow notifications from a service worker: the toast still shows
          }
        }
        if (msg.t === 'alert') setState((s) => (s ? { ...s, unread: s.unread + 1 } : s));
      }
      refresh();
    },
    [chime, navigate, refresh, openLive],
  );

  // A doorbell press's picture arrives after its toast (the hub asks the doorbell for a snapshot, or uses the clip's
  // frame): when its event says it has stills, the toast that still has none shows the picture.
  const toastsRef = useRef(toasts);
  toastsRef.current = toasts;
  const fillStill = useCallback((event: string) => {
    if (!toastsRef.current.some((t) => t.event === event && !t.still)) return;
    api.event(event).then(
      (ev) => {
        const pick = ev.stills.find((s) => s.role === 'best') ?? ev.stills[0];
        if (pick && mounted.current) dispatchToasts({ type: 'still', event, still: pick.id });
      },
      () => undefined,
    );
  }, []);

  useLive((signal) => {
    switch (signal.t) {
      case 'alert':
      case 'doorbell':
        announce(signal);
        break;
      case 'motion':
        // Quiet: no toast, no sound, no count. Just the tile.
        dispatchHl({ type: 'motion', camera: signal.camera, ts: signal.ts, now: Date.now(), hl: hlFor(signal.camera) });
        break;
      case 'event':
        // A fresh clip from the queue marks its tile quietly; the hub says which ones are fresh.
        dispatchHl({ type: 'clip', msg: signal, now: Date.now(), hl: hlFor(signal.camera ?? '') });
        break;
      case 'event_updated':
        if (signal.change === 'analysis' || signal.change === 'reviewed' || signal.change === 'deleted') refresh();
        if (signal.change === 'stills') fillStill(signal.event);
        break;
      case 'health':
        // Quiet: a small notice that links to the Health card. No sound, no count, no tile.
        dispatchToasts({ type: 'push', toast: toastFromHealth(signal, checkTitle(signal.check), Date.now()) });
        break;
      case 'resync':
        fetchState();
        loadCameraHl();
        break;
      case 'config_changed':
        loadCameraHl();
        break;
      default:
        break;
    }
  });

  // ---- the highlight clock -------------------------------------------------------------------------

  const earliest = Object.values(hl.active).reduce<number>((min, h) => Math.min(min, h.until), Infinity);
  const anyActive = earliest !== Infinity;
  useEffect(() => {
    if (!anyActive) return;
    const tick = () => {
      const now = Date.now();
      setNowMs(now);
      dispatchHl({ type: 'expire', now });
    };
    tick();
    const every = window.setInterval(tick, TICK_MS);
    const atEnd = window.setTimeout(tick, Math.max(0, earliest - Date.now()) + 50);
    return () => {
      window.clearInterval(every);
      window.clearTimeout(atEnd);
    };
  }, [anyActive, earliest]);

  const highlight = useCallback((camera: string) => {
    const h = hl.active[camera];
    return isActive(h, nowMs) ? h : undefined;
  }, [hl.active, nowMs]);
  const clearHighlight = useCallback((camera: string) => dispatchHl({ type: 'clear', camera }), []);
  const dismissToast = useCallback((id: string) => dispatchToasts({ type: 'dismiss', id }), []);

  // ---- sound ----------------------------------------------------------------------------------------------

  // The first click, key press or touch anywhere lets the page make sound.
  useEffect(() => {
    if (unlocked) return;
    const events = ['pointerdown', 'keydown', 'touchstart'] as const;
    const unlock = () => {
      void chime.unlock().then((ok) => {
        if (ok && mounted.current) {
          setUnlocked(true);
          for (const e of events) window.removeEventListener(e, unlock, true);
        }
      });
    };
    for (const e of events) window.addEventListener(e, unlock, true);
    return () => {
      for (const e of events) window.removeEventListener(e, unlock, true);
    };
  }, [chime, unlocked]);

  const setSoundOn = useCallback((on: boolean) => {
    setSoundOnState(on);
    writePref(SOUND_KEY, on ? 'on' : 'off');
  }, []);
  const enableSound = useCallback(async () => {
    const ok = await chime.unlock();
    if (ok) {
      setUnlocked(true);
      setSoundOn(true);
      chime.play('alert');
    }
  }, [chime, setSoundOn]);
  const testSound = useCallback(() => {
    void chime.unlock().then((ok) => {
      if (ok) {
        setUnlocked(true);
        chime.play('alert');
      }
    });
  }, [chime]);

  // ---- desktop notification (opt-in; never asked for on its own) --------------------------------------

  const setDesktop = useCallback(async (on: boolean) => {
    const n = notificationApi();
    if (!on || !n) {
      setDesktopOnState(false);
      writePref(DESKTOP_KEY, 'off');
      return;
    }
    let p = permissionNow();
    if (p === 'default') {
      try {
        const answer = await n.requestPermission();
        p = answer === 'granted' || answer === 'denied' ? answer : 'default';
      } catch {
        p = permissionNow();
      }
      setPermission(p);
    }
    const granted = p === 'granted';
    setDesktopOnState(granted);
    writePref(DESKTOP_KEY, granted ? 'on' : 'off');
  }, []);

  // ---- the page title ----------------------------------------------------------------------------------------

  const unread = state?.unread ?? 0;
  const baseTitle = useRef<string | null>(null);
  useEffect(() => {
    if (baseTitle.current === null) baseTitle.current = document.title.replace(/^\(\d+\+?\)\s*/, '');
    document.title = unread > 0 ? `(${unread > 99 ? '99+' : unread}) ${baseTitle.current}` : baseTitle.current;
  }, [unread]);
  useEffect(
    () => () => {
      if (baseTitle.current !== null) document.title = baseTitle.current;
    },
    [],
  );

  // ---- an expired sign-in: the socket is down and the session says so --------------------------------------

  useEffect(() => {
    if (status === 'open') {
      setSignedOut(false);
      return;
    }
    if (status !== 'reconnecting') return;
    const probe = () => {
      api.me().then(
        (me) => {
          if (mounted.current && looksSignedOut(null, me)) setSignedOut(true);
        },
        (err: unknown) => {
          if (mounted.current && looksSignedOut(err)) setSignedOut(true);
        },
      );
    };
    const first = window.setTimeout(probe, 3000);
    const again = window.setInterval(probe, 30_000);
    return () => {
      window.clearTimeout(first);
      window.clearInterval(again);
    };
  }, [status]);

  const value = useMemo<AlertsValue>(
    () => ({
      state,
      unread,
      refresh,
      toasts,
      dismissToast,
      highlight,
      nowMs,
      clearHighlight,
      sound: { on: soundOn, unlocked, setOn: setSoundOn, enable: enableSound, test: testSound },
      desktop: { permission, on: desktopOn && permission === 'granted', setOn: setDesktop },
      live: { request: liveReq, open: openLiveByHand, close: closeLive },
      autoLive: { on: autoLiveOn, setOn: setAutoLive },
      signedOut,
    }),
    [state, unread, refresh, toasts, dismissToast, highlight, nowMs, clearHighlight, soundOn, unlocked, setSoundOn, enableSound, testSound, permission, desktopOn, setDesktop, liveReq, openLiveByHand, closeLive, autoLiveOn, setAutoLive, signedOut],
  );
  return <AlertsContext.Provider value={value}>{children}</AlertsContext.Provider>;
}
