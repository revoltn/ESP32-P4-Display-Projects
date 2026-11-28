import { useCallback, useEffect, useRef, useState } from 'react';

export interface Resource<T> {
  data: T | undefined;
  error: unknown;
  loading: boolean;
  /** Fetch again. `quiet` keeps the current data on screen while it loads. */
  reload: (quiet?: boolean) => void;
  /** Replace the data locally (after a write that returned the new value). */
  set: (value: T) => void;
}

/** Load something from the hub when `key` changes; the newest request wins. */
export function useResource<T>(load: (signal: AbortSignal) => Promise<T>, key: unknown[] = []): Resource<T> {
  const [data, setData] = useState<T | undefined>(undefined);
  const [error, setError] = useState<unknown>(null);
  const [loading, setLoading] = useState(true);
  const loader = useRef(load);
  loader.current = load;
  const current = useRef<AbortController | null>(null);

  const run = useCallback((quiet: boolean) => {
    current.current?.abort();
    const ctrl = new AbortController();
    current.current = ctrl;
    if (!quiet) setLoading(true);
    loader.current(ctrl.signal).then(
      (value) => {
        if (ctrl.signal.aborted) return;
        setData(value);
        setError(null);
        setLoading(false);
      },
      (err: unknown) => {
        if (ctrl.signal.aborted) return;
        setError(err);
        setLoading(false);
      },
    );
  }, []);

  useEffect(() => {
    run(false);
    return () => current.current?.abort();
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, key);

  const reload = useCallback((quiet = true) => run(quiet), [run]);
  const set = useCallback((value: T) => setData(value), []);
  return { data, error, loading, reload, set };
}

/** Run `fn` at most once per `ms`, at the end of a burst. */
export function useDebounced(fn: () => void, ms: number): () => void {
  const ref = useRef(fn);
  ref.current = fn;
  const timer = useRef<ReturnType<typeof setTimeout> | null>(null);
  useEffect(() => () => {
    if (timer.current) clearTimeout(timer.current);
  }, []);
  return useCallback(() => {
    if (timer.current) clearTimeout(timer.current);
    timer.current = setTimeout(() => {
      timer.current = null;
      ref.current();
    }, ms);
  }, [ms]);
}
