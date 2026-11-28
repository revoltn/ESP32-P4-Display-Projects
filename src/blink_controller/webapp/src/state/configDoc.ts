import { useCallback, useEffect, useRef, useState } from 'react';
import { ApiError } from '../api/client';
import { api } from '../api/endpoints';
import type { ConfigBody, ConfigDoc } from '../api/types';
import { useLive } from './live';

/**
 * The configuration for a page that changes a few things at once-off (alert targets and rules):
 * `mutate` builds a merge patch from the newest document and sends it with If-Match. When someone
 * else saved first (412) it loads their version and builds the patch again, once, so a click is
 * not lost to a conflict that does not touch what it changes. 422 and everything else throw.
 */
export function useConfigDoc() {
  const [body, setBody] = useState<ConfigBody | null>(null);
  const [error, setError] = useState<unknown>(null);
  const bodyRef = useRef<ConfigBody | null>(null);
  const saving = useRef(false);

  const keep = useCallback((next: ConfigBody) => {
    bodyRef.current = next;
    setBody(next);
    setError(null);
  }, []);

  const load = useCallback(async () => {
    try {
      keep(await api.config());
    } catch (err) {
      setError(err);
    }
  }, [keep]);

  useEffect(() => {
    void load();
  }, [load]);

  // Someone else's change (or my own, announced before the answer arrives): read it unless I am saving.
  useLive((signal) => {
    if ((signal.t === 'config_changed' || signal.t === 'resync') && !saving.current) void load();
  });

  const mutate = useCallback(
    async (build: (doc: ConfigDoc) => Record<string, unknown> | null): Promise<ConfigBody> => {
      saving.current = true;
      try {
        let base = bodyRef.current ?? (await api.config());
        for (let attempt = 0; ; attempt++) {
          const patch = build(base.config);
          if (patch === null) return base;
          try {
            const next = await api.patchConfig(patch, base.etag);
            keep(next);
            return next;
          } catch (err) {
            if (err instanceof ApiError && err.status === 412 && attempt === 0) {
              base = await api.config();
              keep(base);
              continue;
            }
            throw err;
          }
        }
      } finally {
        saving.current = false;
      }
    },
    [keep],
  );

  return { body, error, mutate, reload: load };
}
