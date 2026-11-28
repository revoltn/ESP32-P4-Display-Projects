// The page's side of the service worker: register it (production builds only, from main.tsx), follow its state,
// offer "a new version is ready" and reload on consent, and keep the browser's install offer for the menu.
// State lives in a small store; React reads it through state/push.tsx.

export interface AppState {
  /** This browser can run a service worker (and so install the app and get notifications). */
  supported: boolean;
  /** A worker is registered for this site. */
  registered: boolean;
  /** This page is controlled by the worker (it opens offline next time). */
  controlled: boolean;
  /** A new version is installed and waiting for "Reload". */
  updateReady: boolean;
  /** The browser offered "Install app" (Chrome, Edge, Samsung Internet on Android and desktop). */
  canInstall: boolean;
  /** Running as the installed app (its own window, no address bar). */
  standalone: boolean;
}

interface InstallPromptEvent extends Event {
  prompt(): Promise<void>;
  userChoice: Promise<{ outcome: 'accepted' | 'dismissed' }>;
}

function standaloneNow(): boolean {
  try {
    return window.matchMedia?.('(display-mode: standalone)').matches === true || (navigator as unknown as { standalone?: boolean }).standalone === true;
  } catch {
    return false;
  }
}

let state: AppState = {
  supported: typeof navigator !== 'undefined' && 'serviceWorker' in navigator,
  registered: false,
  controlled: typeof navigator !== 'undefined' && !!navigator.serviceWorker?.controller,
  updateReady: false,
  canInstall: false,
  standalone: typeof window !== 'undefined' && standaloneNow(),
};
const listeners = new Set<() => void>();
let installEvent: InstallPromptEvent | null = null;
let registration: ServiceWorkerRegistration | null = null;
let reloadOnChange = false;

function set(next: Partial<AppState>): void {
  state = { ...state, ...next };
  for (const fn of listeners) fn();
}

export const appState = {
  get: (): AppState => state,
  subscribe(fn: () => void): () => void {
    listeners.add(fn);
    return () => listeners.delete(fn);
  },
};

export function currentRegistration(): ServiceWorkerRegistration | null {
  return registration;
}

/** Catch the browser's install offer early (it fires once, soon after load). Called from main.tsx in every build. */
export function listenForInstall(): void {
  window.addEventListener('beforeinstallprompt', (e) => {
    e.preventDefault(); // our menu offers it instead of the browser's mini-bar
    installEvent = e as InstallPromptEvent;
    set({ canInstall: true });
  });
  window.addEventListener('appinstalled', () => {
    installEvent = null;
    set({ canInstall: false });
  });
  try {
    window.matchMedia?.('(display-mode: standalone)').addEventListener?.('change', () => set({ standalone: standaloneNow() }));
  } catch {
    // old browsers
  }
}

/** Show the browser's install dialog. Returns what the person chose, or null when there is no offer. */
export async function promptInstall(): Promise<'accepted' | 'dismissed' | null> {
  const e = installEvent;
  if (!e) return null;
  installEvent = null;
  set({ canInstall: false });
  await e.prompt();
  return (await e.userChoice).outcome;
}

function watch(reg: ServiceWorkerRegistration): void {
  const waitingNow = () => {
    if (reg.waiting && navigator.serviceWorker.controller) set({ updateReady: true });
  };
  waitingNow();
  reg.addEventListener('updatefound', () => {
    const worker = reg.installing;
    worker?.addEventListener('statechange', () => {
      if (worker.state === 'installed') waitingNow();
    });
  });
}

export async function registerServiceWorker(): Promise<void> {
  if (!state.supported) return;
  navigator.serviceWorker.addEventListener('controllerchange', () => {
    set({ controlled: true });
    if (reloadOnChange) window.location.reload();
  });
  try {
    registration = await navigator.serviceWorker.register('/sw.js', { scope: '/', updateViaCache: 'none' });
  } catch {
    return; // signed out while loading, or storage blocked: the app works without it
  }
  set({ registered: true, controlled: !!navigator.serviceWorker.controller });
  watch(registration);
  // Look for a new version when the app comes back to the front (phones keep it open for days).
  document.addEventListener('visibilitychange', () => {
    if (document.visibilityState === 'visible') void registration?.update().catch(() => undefined);
  });
}

/** The person said "Reload": let the waiting version take over, then reload once it has. */
export function applyUpdate(): void {
  const waiting = registration?.waiting;
  if (!waiting) {
    window.location.reload();
    return;
  }
  reloadOnChange = true;
  waiting.postMessage({ t: 'skip-waiting' });
}

/** Tests. */
export function setAppStateForTests(next: Partial<AppState>, reg: ServiceWorkerRegistration | null = registration): void {
  registration = reg;
  set(next);
}
