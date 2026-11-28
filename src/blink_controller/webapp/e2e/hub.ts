// Helpers shared by the global setup and the tests: where the hub runs, and the display simulator.

import { spawnSync, type SpawnSyncReturns } from 'node:child_process';
import { existsSync, readFileSync } from 'node:fs';
import { join } from 'node:path';
import { fileURLToPath } from 'node:url';
import type { Browser, BrowserContextOptions, Page } from '@playwright/test';

export const WEBAPP = fileURLToPath(new URL('..', import.meta.url));
export const HUB_DIR = join(WEBAPP, '..', 'hub');
export const E2E_DIR = join(WEBAPP, '_e2e');
export const STATE_FILE = join(E2E_DIR, 'state.json');

export interface E2EState {
  runDir: string;
  cardDir: string;
  shotsDir: string;
  webPort: number;
  devicePort: number;
  viewerProxyPort: number;
  adminProxyPort: number;
  familyProxyPort: number;
  deviceId: string;
  deviceKey: string;
  hubPid: number;
  manifest: { clips: { path: string; camera?: string; utc?: string; expect: string }[] };
}

export function state(): E2EState {
  if (!existsSync(STATE_FILE)) throw new Error('no e2e state: the global setup did not run');
  return JSON.parse(readFileSync(STATE_FILE, 'utf8')) as E2EState;
}

export function uv(args: string[], timeoutMs = 240_000): SpawnSyncReturns<string> {
  const res = spawnSync('uv', args, { cwd: HUB_DIR, encoding: 'utf8', timeout: timeoutMs, windowsHide: true });
  if (res.error) throw res.error;
  if (res.status !== 0) throw new Error(`uv ${args.join(' ')} failed (${res.status}):\n${res.stderr}\n${res.stdout}`);
  return res;
}

/** One pass of tools/sim_display.py against the hub: register, scan the card, upload what is new. */
export function runSimulator(s: Pick<E2EState, 'devicePort' | 'deviceKey' | 'deviceId' | 'cardDir'>): Record<string, unknown> {
  const res = uv([
    'run', 'python', 'tools/sim_display.py',
    '--hub', `http://127.0.0.1:${s.devicePort}`,
    '--device-id', s.deviceId,
    '--key', s.deviceKey,
    '--card', join(s.cardDir, 'volume'),
    '--settle', '1',
    '--listen', '2',
    '--quiet',
  ]);
  const summary = JSON.parse(res.stdout) as Record<string, unknown>;
  if (summary.ok !== true) throw new Error(`simulator pass failed: ${res.stdout}`);
  return summary;
}

/**
 * A new motion clip on the card, recorded "now" by the Front camera (layout A path, UTC time),
 * made with the fake card's own ffmpeg recipe but a picture no other clip has.
 */
export function addClipToCard(cardDir: string, camera = 'Front', variant?: number): { path: string; utc: Date } {
  const now = new Date();
  const p2 = (n: number) => String(n).padStart(2, '0');
  const yy = p2(now.getUTCFullYear() % 100);
  const mm = p2(now.getUTCMonth() + 1);
  const dd = p2(now.getUTCDate());
  const hms = `${p2(now.getUTCHours())}-${p2(now.getUTCMinutes())}-${p2(now.getUTCSeconds())}`;
  const rel = `blink/${yy}-${mm}/${yy}-${mm}-${dd}/${hms}_${camera}_001.mp4`;
  const target = join(cardDir, 'volume', ...rel.split('/'));
  // A random picture, so two clips are not the same file (the hub files a copy only once); a test may pick its own.
  const picture = variant ?? 40 + Math.floor(Math.random() * 40);
  uv([
    'run', 'python', '-c',
    'import sys; sys.path.insert(0, "tools"); from pathlib import Path; import make_fake_card as m; ' +
      'm.run_ffmpeg("ffmpeg", Path(sys.argv[1]), sys.argv[2], 4.0, variant=int(sys.argv[3]))',
    target, camera, String(picture),
  ]);
  return { path: rel, utc: now };
}

export const IDENTITY = {
  viewer: { 'Remote-User': 'kim', 'Remote-Name': 'Kim', 'Remote-Role': 'viewer' },
  admin: { 'Remote-User': 'alex', 'Remote-Name': 'Alex', 'Remote-Role': 'admin' },
  family: { 'Remote-User': 'fay', 'Remote-Name': 'Fay', 'Remote-Role': 'family' },
} as const;

/** The stand-in proxy for a role (e2e/proxy.ts); the hub trusts it as 127.0.0.1. */
export function proxyUrl(role: keyof typeof IDENTITY): string {
  const s = state();
  return `http://127.0.0.1:${role === 'viewer' ? s.viewerProxyPort : role === 'family' ? s.familyProxyPort : s.adminProxyPort}`;
}

/**
 * Report everything that goes wrong in a page into pageErrors, which each spec checks stays empty: script
 * errors, console errors, and every Content-Security-Policy violation (the hub's policy, websec.py), which a
 * `securitypolicyviolation` listener in the page turns into a console error even where the browser would only warn.
 */
export async function watch(page: Page, label: string): Promise<void> {
  page.on('pageerror', (err) => pageErrors.push(`${label}: ${err.message}`));
  page.on('console', (msg) => {
    if (msg.type() === 'error' && !/Failed to load resource/.test(msg.text())) pageErrors.push(`${label}: console: ${msg.text()}`);
  });
  await page.addInitScript(() => {
    document.addEventListener('securitypolicyviolation', (e) => {
      console.error(`CSP violation: ${e.violatedDirective} blocked ${e.blockedURI || '(inline)'} at ${e.sourceFile || '?'}:${e.lineNumber}`);
    });
  });
}

/**
 * A browser signed in as `role`: it talks to the stand-in proxy, which adds the identity headers
 * to every request (the WebSocket upgrade and downloads included), as Pangolin does. The browser
 * itself sends no identity at all.
 */
export async function openAs(browser: Browser, role: keyof typeof IDENTITY, path: string, options: BrowserContextOptions = {}): Promise<Page> {
  const ctx = await browser.newContext({ ...options, baseURL: proxyUrl(role) });
  const page = await ctx.newPage();
  await watch(page, path);
  await page.goto(path);
  return page;
}

/** Script errors seen by any page; each test checks this stays empty. */
export const pageErrors: string[] = [];

export function shot(name: string): string {
  return join(state().shotsDir, `${name}.png`);
}
