import { useMemo } from 'react';
import { api } from '../api/endpoints';
import type { Camera } from '../api/types';
import { useLive } from './live';
import { useDebounced, useResource } from './useResource';

/** The camera list for names and filter choices; refreshed when the configuration changes. */
export function useCameras(): { cameras: Camera[]; nameOf: (id: string | null) => string } {
  const res = useResource(() => api.cameras(), []);
  const refetch = useDebounced(() => res.reload(true), 500);
  useLive((s) => {
    if (s.t === 'config_changed' || s.t === 'resync') refetch();
  });
  const cameras = res.data?.cameras ?? [];
  const nameOf = useMemo(() => {
    const names = new Map(cameras.map((c) => [c.id, c.name]));
    return (id: string | null) => (id ? (names.get(id) ?? id) : 'Hub');
  }, [cameras]);
  return { cameras, nameOf };
}
