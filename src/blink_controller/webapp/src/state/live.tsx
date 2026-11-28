import { createContext, useCallback, useContext, useEffect, useMemo, useRef, useState, type ReactNode } from 'react';
import { LiveSocket, liveUrl, type LiveStatus } from '../api/live';
import type { HubMessage } from '../api/types';

/** What a page hears: a hub message, or "resync" after a reconnect (refetch everything shown). */
export type LiveSignal = HubMessage | { t: 'resync' };
type Listener = (signal: LiveSignal) => void;

interface LiveContextValue {
  status: LiveStatus;
  subscribe: (fn: Listener) => () => void;
}

const LiveContext = createContext<LiveContextValue>({
  status: 'stopped',
  subscribe: () => () => undefined,
});

export interface LiveProviderProps {
  children: ReactNode;
  /** Tests pass their own socket. */
  socketFactory?: (handlers: { onMessage: (m: HubMessage) => void; onStatus: (s: LiveStatus) => void; onResync: () => void }) => {
    start(): void;
    stop(): void;
    reconnectNow?(): void;
  };
}

export function LiveProvider({ children, socketFactory }: LiveProviderProps) {
  const [status, setStatus] = useState<LiveStatus>('connecting');
  const listeners = useRef(new Set<Listener>());

  useEffect(() => {
    const emit = (signal: LiveSignal) => {
      for (const fn of [...listeners.current]) {
        try {
          fn(signal);
        } catch (err) {
          console.error('live listener failed', err);
        }
      }
    };
    const handlers = { onMessage: emit, onStatus: setStatus, onResync: () => emit({ t: 'resync' }) };
    const socket = socketFactory
      ? socketFactory(handlers)
      : new LiveSocket({ url: liveUrl(), ...handlers });
    socket.start();
    const wake = () => {
      if (document.visibilityState === 'visible') socket.reconnectNow?.();
    };
    document.addEventListener('visibilitychange', wake);
    window.addEventListener('online', wake);
    return () => {
      document.removeEventListener('visibilitychange', wake);
      window.removeEventListener('online', wake);
      socket.stop();
    };
  }, [socketFactory]);

  const subscribe = useCallback((fn: Listener) => {
    listeners.current.add(fn);
    return () => {
      listeners.current.delete(fn);
    };
  }, []);
  const value = useMemo<LiveContextValue>(() => ({ status, subscribe }), [status, subscribe]);
  return <LiveContext.Provider value={value}>{children}</LiveContext.Provider>;
}

export function useLiveStatus(): LiveStatus {
  return useContext(LiveContext).status;
}

/** Call `handler` for every live signal while the component is mounted. */
export function useLive(handler: Listener): void {
  const { subscribe } = useContext(LiveContext);
  const ref = useRef(handler);
  ref.current = handler;
  useEffect(() => subscribe((signal) => ref.current(signal)), [subscribe]);
}
