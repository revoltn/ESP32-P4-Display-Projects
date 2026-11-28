// What the page shows about the connection to the hub: offline (with the time of the data on screen), a
// sign-in that ran out, and actions waiting to be sent. A tiny store any component can subscribe to
// (React: useSyncExternalStore in state/offline.ts); the data layer (reads.ts, outbox.ts) writes it.

export interface OfflineStatus {
  /** The last read could not reach the hub; what is shown came from this device. */
  offline: boolean;
  /** When the cached data on screen was received (epoch ms), while offline. */
  asOf: number | null;
  /** The proxy wants a new sign-in (a redirect or a 401). Never shown as "offline", never cached. */
  signIn: boolean;
  /** Actions waiting in the outbox. */
  waiting: number;
  /** Short messages for the person: an action the hub refused on replay, data cleared. Newest last. */
  notices: { id: number; text: string }[];
}

const INITIAL: OfflineStatus = { offline: false, asOf: null, signIn: false, waiting: 0, notices: [] };

let state: OfflineStatus = INITIAL;
const listeners = new Set<() => void>();
let noticeSeq = 0;

function set(next: Partial<OfflineStatus>): void {
  const merged = { ...state, ...next };
  if (
    merged.offline === state.offline &&
    merged.asOf === state.asOf &&
    merged.signIn === state.signIn &&
    merged.waiting === state.waiting &&
    merged.notices === state.notices
  ) {
    return;
  }
  state = merged;
  for (const fn of listeners) fn();
}

export const offlineStatus = {
  get: (): OfflineStatus => state,
  subscribe(fn: () => void): () => void {
    listeners.add(fn);
    return () => listeners.delete(fn);
  },
  /** A read was answered by the hub. */
  online(): void {
    set({ offline: false, asOf: null, signIn: false });
  },
  /** A read was answered from this device's copy, received at `savedAt`; the oldest shown wins. */
  servedFromCache(savedAt: number): void {
    set({ offline: true, asOf: state.offline && state.asOf !== null ? Math.min(state.asOf, savedAt) : savedAt });
  },
  /** The hub could not be reached and there was nothing kept. */
  unreachable(): void {
    set({ offline: true });
  },
  signInNeeded(): void {
    set({ signIn: true, offline: false, asOf: null });
  },
  setWaiting(n: number): void {
    set({ waiting: n });
  },
  notify(text: string): void {
    set({ notices: [...state.notices.slice(-4), { id: ++noticeSeq, text }] });
  },
  dismiss(id: number): void {
    set({ notices: state.notices.filter((n) => n.id !== id) });
  },
  /** Tests. */
  reset(): void {
    state = INITIAL;
    for (const fn of listeners) fn();
  },
};
