import { createContext, useCallback, useContext, useEffect, useState, type ReactNode } from 'react';
import { ApiError } from '../api/client';
import { api } from '../api/endpoints';
import type { Me } from '../api/types';
import { can, type Ability } from '../lib/roles';
import { useLive } from './live';

interface SessionValue {
  me: Me;
  isAdmin: boolean;
  /** What this role may do (lib/roles.ts); the hub enforces it, the app hides the rest. */
  can: (what: Ability) => boolean;
  /** The hub's zone (system.timezone). Every time on screen uses it. */
  timeZone: string;
  reload: () => void;
}

const SessionContext = createContext<SessionValue | null>(null);

type Load = { state: 'loading' } | { state: 'ready'; me: Me } | { state: 'error'; error: unknown };

export function SessionProvider({ children, fallback }: { children: ReactNode; fallback: (load: Load, retry: () => void) => ReactNode }) {
  const [load, setLoad] = useState<Load>({ state: 'loading' });

  const fetchMe = useCallback(async (quiet: boolean) => {
    if (!quiet) setLoad({ state: 'loading' });
    try {
      const me = await api.me();
      setLoad({ state: 'ready', me });
    } catch (error) {
      // A quiet refresh that fails keeps what we have; the next one may work.
      if (!quiet) setLoad({ state: 'error', error });
    }
  }, []);

  useEffect(() => {
    void fetchMe(false);
  }, [fetchMe]);

  useLive((signal) => {
    if (signal.t === 'blink') {
      setLoad((prev) => (prev.state === 'ready' ? { state: 'ready', me: { ...prev.me, blink: signal.state } } : prev));
    } else if (signal.t === 'config_changed' || signal.t === 'resync') {
      // The zone, the public address or the role names may have changed.
      void fetchMe(true);
    } else if (signal.t === 'hello') {
      setLoad((prev) => (prev.state === 'ready' && prev.me.blink !== signal.blink ? { state: 'ready', me: { ...prev.me, blink: signal.blink } } : prev));
    }
  });

  if (load.state !== 'ready') return <>{fallback(load, () => void fetchMe(false))}</>;
  const value: SessionValue = {
    me: load.me,
    isAdmin: load.me.role === 'admin',
    can: (what) => can(load.me.role, what),
    timeZone: load.me.timezone,
    reload: () => void fetchMe(true),
  };
  return <SessionContext.Provider value={value}>{children}</SessionContext.Provider>;
}

export function useSession(): SessionValue {
  const value = useContext(SessionContext);
  if (!value) throw new Error('useSession outside SessionProvider');
  return value;
}

export function isAuthProblem(error: unknown): error is ApiError {
  return error instanceof ApiError && (error.status === 401 || error.status === 403);
}

export type { Load as SessionLoad };
