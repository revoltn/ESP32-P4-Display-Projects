// Start a real hub for the tests: loopback only, fresh folders under webapp/_e2e/, serving
// webapp/dist, with one display key. Then feed it: a fake card and one simulator pass.

import { spawn } from 'node:child_process';
import { existsSync, mkdirSync, openSync, readFileSync, writeFileSync } from 'node:fs';
import { join } from 'node:path';
import { E2E_DIR, HUB_DIR, IDENTITY, runSimulator, STATE_FILE, uv, WEBAPP, type E2EState } from './hub';
import { startProxy } from './proxy';

async function waitHealthy(url: string, ms: number): Promise<void> {
  const until = Date.now() + ms;
  let last = '';
  while (Date.now() < until) {
    try {
      const res = await fetch(url);
      if (res.ok) return;
      last = `HTTP ${res.status}`;
    } catch (err) {
      last = String(err);
    }
    await new Promise((r) => setTimeout(r, 500));
  }
  throw new Error(`hub did not come up at ${url}: ${last}`);
}

export default async function globalSetup(): Promise<() => Promise<void>> {
  const dist = join(WEBAPP, 'dist');
  if (!existsSync(join(dist, 'index.html'))) throw new Error('webapp/dist is missing: run `npm run build` first');

  // A leftover hub from an aborted run would hold the ports.
  if (existsSync(STATE_FILE)) {
    try {
      const old = JSON.parse(readFileSync(STATE_FILE, 'utf8')) as E2EState;
      const { stopHub } = await import('./global-teardown');
      stopHub(old.hubPid);
    } catch {
      // nothing to stop
    }
  }

  const stamp = new Date().toISOString().replace(/[:.]/g, '-');
  const runDir = join(E2E_DIR, `run-${stamp}`);
  const cardDir = join(runDir, 'card');
  const shotsDir = process.env.E2E_SHOTS || join(E2E_DIR, 'shots');
  mkdirSync(join(runDir, 'share'), { recursive: true });
  mkdirSync(join(runDir, 'data'), { recursive: true });
  mkdirSync(shotsDir, { recursive: true });

  const webPort = Number(process.env.E2E_WEB_PORT ?? 18781);
  const devicePort = Number(process.env.E2E_DEVICE_PORT ?? 18780);
  const viewerProxyPort = webPort + 10;
  const adminProxyPort = webPort + 11;
  const familyProxyPort = webPort + 12;
  const deviceId = 'display-1';
  const deviceKey = `e2e-${Math.random().toString(36).slice(2, 12)}`;

  uv(['run', 'python', 'tools/make_fake_card.py', cardDir]);
  const manifest = JSON.parse(readFileSync(join(cardDir, 'manifest.json'), 'utf8')) as E2EState['manifest'];

  const log = openSync(join(runDir, 'hub.log'), 'a');
  const hub = spawn('uv', ['run', 'blink-hub'], {
    cwd: HUB_DIR,
    env: {
      ...process.env,
      // Always both folders: the defaults are the container's /share and /data.
      BLINK_HUB_SHARE_DIR: join(runDir, 'share'),
      BLINK_HUB_DATA_DIR: join(runDir, 'data'),
      BLINK_HUB_DEVICE_HOST: '127.0.0.1',
      BLINK_HUB_WEB_HOST: '127.0.0.1',
      BLINK_HUB_DEVICE_PORT: String(devicePort),
      BLINK_HUB_WEB_PORT: String(webPort),
      BLINK_HUB_DEVICE_KEYS: `${deviceId}:${deviceKey}`,
      BLINK_HUB_TRUSTED_PROXIES: '127.0.0.1/32',
      BLINK_HUB_WEB_DIST: dist,
      BLINK_HUB_BREAK_GLASS_TOKEN: '',
      BLINK_HUB_BLINK_ENABLED: 'false', // these tests are about a hub without Blink; hub/tests cover the client
      BLINK_HUB_WEBPUSH_TEST_HOSTS: '127.0.0.1', // e2e/pwa.spec.ts: a fake push service on loopback, never a real one
    },
    stdio: ['ignore', log, log],
    detached: process.platform !== 'win32',
    windowsHide: true,
  });
  if (!hub.pid) throw new Error('could not start the hub');
  hub.unref();

  const s: E2EState = { runDir, cardDir, shotsDir, webPort, devicePort, viewerProxyPort, adminProxyPort, familyProxyPort, deviceId, deviceKey, hubPid: hub.pid, manifest };
  writeFileSync(STATE_FILE, JSON.stringify(s, null, 2));
  await waitHealthy(`http://127.0.0.1:${webPort}/healthz`, 90_000);

  // Pangolin stand-ins, one per role. They live in the runner process for the whole run.
  const proxies = [
    await startProxy(viewerProxyPort, webPort, IDENTITY.viewer),
    await startProxy(adminProxyPort, webPort, IDENTITY.admin),
    await startProxy(familyProxyPort, webPort, IDENTITY.family),
  ];

  // The health watch's first round (a minute after the start) would announce this hub's real problems (no detection
  // model, no Blink) on every open page and target, at a moment that depends on how fast the run is. Its alerts are
  // tested in hub/tests/test_health.py; here the pages read GET /health and the tests play the `health` message.
  // Node's fetch sends Sec-Fetch-Mode, so the hub's Origin rule (websec.py) treats it as a browser: it names the
  // admin proxy's own address as its Origin, as the app's page would (the proxy keeps Host).
  const adminOrigin = `http://127.0.0.1:${adminProxyPort}`;
  const cfgUrl = `${adminOrigin}/api/v1/config`;
  const cfg = await fetch(cfgUrl);
  const etag = cfg.headers.get('etag') ?? '';
  const off = await fetch(cfgUrl, {
    method: 'PATCH',
    headers: { 'Content-Type': 'application/json', 'If-Match': etag, Origin: adminOrigin },
    body: JSON.stringify({ system: { health: { enabled: false } } }),
  });
  if (!off.ok) throw new Error(`could not switch health alerts off: HTTP ${off.status}`);

  runSimulator(s);
  // The pipeline makes stills and thumbnails after filing; give it a moment.
  await new Promise((r) => setTimeout(r, 2000));

  return async () => {
    await Promise.all(
      proxies.map(
        (p) =>
          new Promise<void>((resolve) => {
            p.closeAllConnections();
            p.close(() => resolve());
          }),
      ),
    );
  };
}
