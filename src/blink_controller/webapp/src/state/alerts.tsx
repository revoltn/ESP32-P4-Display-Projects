// Alerts as the page sees them: the unread count (nav badge and page title), toasts, the dashboard
// tile highlight, the alert sound and the optional desktop notification, and the notice that
// the sign-in ran out (so alerts never stop silently). It listens to the one socket through
// useLive; the hub's messages are hints and /alerts/state is the truth for the counts.

import { createContext, useCallback, useContext, useEffect, useMemo, useReducer, useRef, useState, type ReactNode } from 'react';
import { useNavigate } from 'react-router';
import { ApiError } from '../api/client';
import { api } from '../api/endpoints';
import type { AlertsState } from '../api/types';
import { chime as sharedChime, DESKTOP_KEY, readPref, SOUND_KEY, writePref, type Chime } from '../lib/chime';
import {
  DEFAULT_HL,
  EMPTY_HIGHLIGHTS,
  highlightReducer,
  isActive,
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

  const soundOnRef = useRef(soundOn);
  soundOnRef.current = soundOn;
  const desktopRef = useRef({ on: desktopOn, permission });
  desktopRef.current = { on: desktopOn, permission };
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
    [chime, navigate, refresh],
  );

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
      signedOut,
    }),
    [state, unread, refresh, toasts, dismissToast, highlight, nowMs, clearHighlight, soundOn, unlocked, setSoundOn, enableSound, testSound, permission, desktopOn, setDesktop, signedOut],
  );
  return <AlertsContext.Provider value={value}>{children}</AlertsContext.Provider>;
}
