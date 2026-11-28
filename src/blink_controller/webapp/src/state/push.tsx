// The installed app and this device's notifications, for the bell menu, the banner and the Notifications page:
// the worker's state (register.ts), the browser's install offer, and whether this device gets notifications
// (permission + push subscription + the hub knowing it). The permission prompt appears only when the person
// presses "Turn on notifications on this device".

import { createContext, useCallback, useContext, useEffect, useMemo, useState, useSyncExternalStore, type ReactNode } from 'react';
import { useNavigate } from 'react-router';
import { ApiError } from '../api/client';
import { describeError } from '../api/endpoints';
import { keyBytes, pushApi, sameKey, type PushTestResult } from '../api/push';
import { appState, applyUpdate, currentRegistration, promptInstall, type AppState } from '../sw/register';

export type DeviceState =
  /** No service worker, Push API or notifications in this browser. */
  | 'unsupported'
  /** Supported, but the app's worker is not running (a development build, or it could not install). */
  | 'no-worker'
  /** The person (or the browser) blocked notifications for this site. */
  | 'blocked'
  | 'off'
  | 'on';

export interface PushValue {
  app: AppState;
  state: DeviceState;
  /** The hub's id for this device while it is on. */
  deviceId: number | null;
  busy: boolean;
  error: string | null;
  enable: () => Promise<void>;
  disable: () => Promise<void>;
  test: () => Promise<PushTestResult | null>;
  install: () => Promise<'accepted' | 'dismissed' | null>;
  applyUpdate: () => void;
  /** Read the state again (after the person changed the browser's site settings). */
  recheck: () => void;
}

const DEVICE_KEY = 'blink.push.device';

export interface PushEnv {
  notification: { permission: string; requestPermission(): Promise<string> } | null;
  pushSupported: boolean;
  registration: () => Promise<ServiceWorkerRegistration | null>;
}

function browserEnv(): PushEnv {
  const w = typeof window === 'undefined' ? undefined : (window as unknown as { Notification?: PushEnv['notification']; PushManager?: unknown });
  return {
    notification: w?.Notification ?? null,
    pushSupported: !!w && 'PushManager' in w && typeof navigator !== 'undefined' && 'serviceWorker' in navigator,
    registration: async () => currentRegistration() ?? (typeof navigator !== 'undefined' && navigator.serviceWorker ? (await navigator.serviceWorker.getRegistration()) ?? null : null),
  };
}

function readId(): number | null {
  try {
    const v = Number(localStorage.getItem(DEVICE_KEY));
    return Number.isFinite(v) && v > 0 ? v : null;
  } catch {
    return null;
  }
}
function writeId(id: number | null): void {
  try {
    if (id === null) localStorage.removeItem(DEVICE_KEY);
    else localStorage.setItem(DEVICE_KEY, String(id));
  } catch {
    // private window
  }
}

const PushContext = createContext<PushValue | null>(null);

const INERT: PushValue = {
  app: appState.get(),
  state: 'unsupported',
  deviceId: null,
  busy: false,
  error: null,
  enable: async () => undefined,
  disable: async () => undefined,
  test: async () => null,
  install: async () => null,
  applyUpdate: () => undefined,
  recheck: () => undefined,
};

/** This device's notifications and the installed app. Outside a PushProvider (some tests): nothing supported. */
export function usePush(): PushValue {
  return useContext(PushContext) ?? INERT;
}

/** A tap on a notification while the app is open: the worker asks the page to go to the event (sw/handlers.ts). */
export function WorkerMessages() {
  const navigate = useNavigate();
  useEffect(() => {
    const sw = typeof navigator !== 'undefined' ? navigator.serviceWorker : undefined;
    if (!sw) return;
    const onMessage = (e: MessageEvent) => {
      const msg = e.data as { t?: string; url?: string } | null;
      if (msg?.t === 'navigate' && typeof msg.url === 'string' && msg.url.startsWith('/') && !msg.url.startsWith('//')) navigate(msg.url);
    };
    sw.addEventListener('message', onMessage);
    return () => sw.removeEventListener('message', onMessage);
  }, [navigate]);
  return null;
}

export function useAppState(): AppState {
  return useSyncExternalStore(appState.subscribe, appState.get, appState.get);
}

export function PushProvider({ children, env: givenEnv }: { children: ReactNode; env?: PushEnv }) {
  const env = useMemo(() => givenEnv ?? browserEnv(), [givenEnv]);
  const app = useAppState();
  const [state, setState] = useState<DeviceState>(() => (!env.pushSupported || !env.notification ? 'unsupported' : 'off'));
  const [deviceId, setDeviceId] = useState<number | null>(readId);
  const [busy, setBusy] = useState(false);
  const [error, setError] = useState<string | null>(null);
  const [check, setCheck] = useState(0);

  // What is true now: permission, the subscription, and (once per page load) telling the hub it is still here.
  useEffect(() => {
    let live = true;
    (async () => {
      if (!env.pushSupported || !env.notification) return setState('unsupported');
      if (env.notification.permission === 'denied') return setState('blocked');
      const reg = await env.registration();
      if (!live) return;
      if (!reg) return setState('no-worker');
      const sub = await reg.pushManager.getSubscription();
      if (!live) return;
      if (!sub || env.notification.permission !== 'granted') {
        setState('off');
        return;
      }
      try {
        const dev = await pushApi.subscribe(sub.toJSON());
        if (!live) return;
        writeId(dev.id);
        setDeviceId(dev.id);
        setState('on');
      } catch (err) {
        if (!live) return;
        // Offline: it was on when last seen, and the subscription is still there.
        if (err instanceof ApiError && (err.status === 0 || err.status >= 500)) setState(readId() ? 'on' : 'off');
        else setState('off');
      }
    })().catch(() => live && setState('off'));
    return () => {
      live = false;
    };
  }, [env, check, app.registered]);

  const enable = useCallback(async () => {
    setBusy(true);
    setError(null);
    try {
      const n = env.notification;
      if (!n || !env.pushSupported) {
        setState('unsupported');
        return;
      }
      const answer = n.permission === 'granted' ? 'granted' : await n.requestPermission();
      if (answer !== 'granted') {
        setState(answer === 'denied' ? 'blocked' : 'off');
        if (answer !== 'denied') setError('Notifications were not allowed. Press the button again and choose Allow.');
        return;
      }
      const reg = await env.registration();
      if (!reg) {
        setState('no-worker');
        return;
      }
      const { key } = await pushApi.key();
      let sub = await reg.pushManager.getSubscription();
      if (sub && !sameKey(sub.options.applicationServerKey, key)) {
        await sub.unsubscribe(); // made with an older key pair of the hub: it would never deliver
        sub = null;
      }
      sub ??= await reg.pushManager.subscribe({ userVisibleOnly: true, applicationServerKey: keyBytes(key) });
      const dev = await pushApi.subscribe(sub.toJSON());
      writeId(dev.id);
      setDeviceId(dev.id);
      setState('on');
    } catch (err) {
      setError(describeError(err));
    } finally {
      setBusy(false);
    }
  }, [env]);

  const disable = useCallback(async () => {
    setBusy(true);
    setError(null);
    try {
      const reg = await env.registration();
      const sub = await reg?.pushManager.getSubscription();
      await sub?.unsubscribe();
      const id = deviceId ?? readId();
      if (id !== null) {
        try {
          await pushApi.removeDevice(id);
        } catch (err) {
          if (!(err instanceof ApiError && err.status === 404)) throw err;
        }
      }
      writeId(null);
      setDeviceId(null);
      setState(env.notification?.permission === 'denied' ? 'blocked' : 'off');
    } catch (err) {
      setError(describeError(err));
    } finally {
      setBusy(false);
    }
  }, [env, deviceId]);

  const test = useCallback(async () => {
    setError(null);
    try {
      return await pushApi.test();
    } catch (err) {
      setError(describeError(err));
      return null;
    }
  }, []);

  const value = useMemo<PushValue>(
    () => ({
      app, state, deviceId, busy, error, enable, disable, test, install: promptInstall, applyUpdate,
      recheck: () => setCheck((n) => n + 1),
    }),
    [app, state, deviceId, busy, error, enable, disable, test],
  );
  return <PushContext.Provider value={value}>{children}</PushContext.Provider>;
}
