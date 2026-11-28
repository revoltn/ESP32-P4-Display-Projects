// GET /health, kept fresh: again on a `health` message, on a system event, a display or Blink change, a
// reconnect, and once a minute (the hub runs its checks every minute).

import { useEffect } from 'react';
import { api } from '../api/endpoints';
import type { HealthResponse } from '../api/types';
import { useLive } from './live';
import { useDebounced, useResource, type Resource } from './useResource';

export const HEALTH_REFRESH_MS = 60_000;

export function useHealth(): Resource<HealthResponse> {
  const res = useResource((signal) => api.health(signal), []);
  const refetch = useDebounced(() => res.reload(true), 500);
  useLive((s) => {
    if (s.t === 'health' || s.t === 'resync' || s.t === 'device' || s.t === 'blink' || (s.t === 'event' && s.kind === 'system')) refetch();
  });
  useEffect(() => {
    const t = setInterval(() => res.reload(true), HEALTH_REFRESH_MS);
    return () => clearInterval(t);
  }, [res.reload]);
  return res;
}
