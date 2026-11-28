// The offline layer as React sees it: the status (lib/offline/status.ts) and the outbox's replay, run when the
// page starts, when the browser says it is online again, when the app comes back to the front, every 30 s while
// something waits, and right after any read reached the hub again.

import { useEffect, useRef, useSyncExternalStore } from 'react';
import { replayOutbox } from '../lib/offline/actions';
import { refreshCount } from '../lib/offline/outbox';
import { offlineStatus, type OfflineStatus } from '../lib/offline/status';

export function useOffline(): OfflineStatus {
  return useSyncExternalStore(offlineStatus.subscribe, offlineStatus.get, offlineStatus.get);
}

const RETRY_MS = 30_000;

/** Mounted once inside the session (the outbox belongs to the signed-in person). Renders nothing. */
export function OfflineSync({ onSent }: { onSent?: () => void }) {
  const status = useOffline();
  const sentRef = useRef(onSent);
  sentRef.current = onSent;

  useEffect(() => {
    let live = true;
    const run = () => {
      void replayOutbox().then((r) => {
        if (live && r.sent > 0) sentRef.current?.();
      });
    };
    void refreshCount().then((n) => n > 0 && run());
    const onVisible = () => document.visibilityState === 'visible' && run();
    window.addEventListener('online', run);
    document.addEventListener('visibilitychange', onVisible);
    return () => {
      live = false;
      window.removeEventListener('online', run);
      document.removeEventListener('visibilitychange', onVisible);
    };
  }, []);

  // Something waits: try again now and then, and as soon as a read gets through.
  const waiting = status.waiting > 0;
  const offline = status.offline;
  useEffect(() => {
    if (!waiting) return;
    if (!offline) void replayOutbox().then((r) => r.sent > 0 && sentRef.current?.());
    const id = window.setInterval(() => void replayOutbox().then((r) => r.sent > 0 && sentRef.current?.()), RETRY_MS);
    return () => window.clearInterval(id);
  }, [waiting, offline]);

  return null;
}
