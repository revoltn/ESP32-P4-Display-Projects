// Tile highlights (2026-11-28) in a real browser against a real hub: the three looks (a doorbell press,
// immediate movement from Blink push, a fresh clip from the queue), their priority, and the per-camera
// settings. The hub here has no Blink and no push, so the hub's own messages are put on the page's
// socket by the test (Playwright's routeWebSocket sits between the page and the hub); the camera list the
// page reads the settings from, and the Settings page that edits them, are the hub's real ones.

import { expect, test, type Browser, type Page, type WebSocketRoute } from '@playwright/test';
import { IDENTITY, pageErrors, proxyUrl, shot } from './hub';

test.describe.configure({ mode: 'serial' });

test.afterEach(() => {
  expect(pageErrors, 'script errors in the page').toEqual([]);
});

const admin = { headers: IDENTITY.admin };
const nowS = () => Math.floor(Date.now() / 1000);

interface Hl {
  bell_s: number;
  mov_s: number;
  clip_s: number;
}

/** A page whose hub socket the test can speak into, as the hub does. */
async function openWithHubSocket(browser: Browser, role: 'viewer' | 'admin', path: string): Promise<{ page: Page; hub: () => WebSocketRoute }> {
  const ctx = await browser.newContext({ baseURL: proxyUrl(role), viewport: { width: 1280, height: 900 } });
  const page = await ctx.newPage();
  page.on('pageerror', (err) => pageErrors.push(`${path}: ${err.message}`));
  page.on('console', (msg) => {
    if (msg.type() === 'error' && !/Failed to load resource/.test(msg.text())) pageErrors.push(`${path}: console: ${msg.text()}`);
  });
  let route: WebSocketRoute | null = null;
  await page.routeWebSocket(/\/api\/v1\/ws$/, (ws) => {
    const server = ws.connectToServer();
    server.onMessage((m) => ws.send(m));
    ws.onMessage((m) => server.send(m));
    route = ws;
  });
  await page.goto(path);
  await expect(page.getByTestId('live-status')).toHaveAttribute('data-status', 'open');
  return { page, hub: () => route! };
}

async function config(request: import('@playwright/test').APIRequestContext) {
  const res = await request.get('/api/v1/config', admin);
  return { etag: res.headers().etag!.replace(/"/g, ''), cfg: (await res.json()).config as { system: { cameras: Record<string, unknown>[] } } };
}

async function setCameras(request: import('@playwright/test').APIRequestContext, edit: (cams: Record<string, unknown>[]) => void) {
  const { etag, cfg } = await config(request);
  const cams = structuredClone(cfg.system.cameras);
  edit(cams);
  const res = await request.patch('/api/v1/config', { ...admin, headers: { ...IDENTITY.admin, 'If-Match': `"${etag}"` }, data: { system: { cameras: cams } } });
  expect(res.status()).toBe(200);
}

const rgb = (hex: string) => {
  const n = parseInt(hex.slice(1), 16);
  return `rgb(${n >> 16}, ${(n >> 8) & 255}, ${n & 255})`;
};
const YELLOW = rgb('#f2e27a');

test('green for a doorbell press and for immediate movement, light yellow for a fresh clip; the stronger one wins', async ({ browser, request }) => {
  // The doorbell press is only for a doorbell camera: make the fake card's Doorbell camera one.
  await setCameras(request, (cams) => {
    for (const c of cams) if (c.id === 'doorbell') c.type = 'doorbell';
  });
  const { page, hub } = await openWithHubSocket(browser, 'viewer', '/');
  await expect(page.getByTestId(/^tile-/)).toHaveCount(4);
  const front = page.getByTestId('tile-front');
  const side = page.getByTestId('tile-side');
  const door = page.getByTestId('tile-doorbell');
  await expect(page.locator('[data-highlight]')).toHaveCount(0); // nothing is highlighted from history on page load

  // The page has read each camera's highlight settings from the camera list every viewer may read.
  const cams = (await (await page.request.get('/api/v1/cameras')).json()).cameras as { id: string; hl: Hl }[];
  expect(cams.find((c) => c.id === 'doorbell')!.hl).toEqual({ bell_s: 30, mov_s: 30, clip_s: 30 });
  expect(cams.find((c) => c.id === 'front')!.hl).toEqual({ bell_s: 0, mov_s: 30, clip_s: 30 });

  // Immediate movement: a quiet green border and the note Movement. No toast, no bell.
  hub().send(JSON.stringify({ t: 'motion', camera: 'front', ts: nowS() }));
  await expect(front).toHaveAttribute('data-highlight', 'motion');
  const green = await front.getByTestId('tile-hl-border').evaluate((el) => {
    const c = getComputedStyle(el);
    return { width: c.borderTopWidth, color: c.borderTopColor, pointer: c.pointerEvents };
  });
  expect(green.width).toBe('6px');
  expect(green.pointer).toBe('none');
  await expect(front.getByTestId('tile-hl-pill')).toContainText('Movement');
  await expect(front.getByTestId('tile-hl-bell')).toHaveCount(0);
  await expect(page.getByTestId('toast')).toHaveCount(0);
  await page.screenshot({ path: shot('21-highlight-movement-green') });

  // A fresh clip from the queue: light yellow, the note Clip · Movement.
  hub().send(JSON.stringify({ t: 'event', event: 'ev_e2e_clip', kind: 'motion', camera: 'side', ts: nowS() - 12, src: 'clip', fresh: true }));
  await expect(side).toHaveAttribute('data-highlight', 'clip');
  const yellow = await side.getByTestId('tile-hl-border').evaluate((el) => getComputedStyle(el).borderTopColor);
  expect(yellow).toBe(YELLOW);
  expect(yellow).not.toBe(green.color);
  await expect(side.getByTestId('tile-hl-pill')).toContainText('Clip · Movement');
  // A backlog clip (the hub does not mark it fresh) shows nothing.
  hub().send(JSON.stringify({ t: 'event', event: 'ev_e2e_old', kind: 'motion', camera: 'doorbell', ts: nowS() - 900, src: 'clip' }));
  await expect(door).not.toHaveAttribute('data-highlight', /.*/);

  // A doorbell press: the same green with the bell. Movement and a clip never take it away.
  hub().send(JSON.stringify({ t: 'doorbell', camera: 'doorbell', ts: nowS(), event: 'ev_e2e_press' }));
  await expect(door).toHaveAttribute('data-highlight', 'doorbell');
  await expect(door.getByTestId('tile-hl-bell')).toBeVisible();
  hub().send(JSON.stringify({ t: 'motion', camera: 'doorbell', ts: nowS() }));
  hub().send(JSON.stringify({ t: 'event', event: 'ev_e2e_clip2', kind: 'motion', camera: 'doorbell', ts: nowS() - 5, src: 'clip', fresh: true }));
  await expect(door).toHaveAttribute('data-highlight', 'doorbell');
  await expect(front).toHaveAttribute('data-highlight', 'motion');
  await expect(page.locator('[data-highlight]')).toHaveCount(3);
  await page.screenshot({ path: shot('22-highlight-three-kinds') });

  // Priority on one tile: movement replaces a clip's yellow with green, a clip never replaces the green.
  hub().send(JSON.stringify({ t: 'motion', camera: 'side', ts: nowS() }));
  await expect(side).toHaveAttribute('data-highlight', 'motion');
  hub().send(JSON.stringify({ t: 'event', event: 'ev_e2e_clip3', kind: 'motion', camera: 'side', ts: nowS() - 5, src: 'clip', fresh: true }));
  await expect(side).toHaveAttribute('data-highlight', 'motion');

  // The middle of a marked picture still takes the click: the overlays are only on the edges.
  const still = (await front.locator('.tile-still').boundingBox())!;
  const middle = await page.evaluate(
    ({ x, y }) => (document.elementFromPoint(x, y) as HTMLElement | null)?.closest('.tile-still-button') !== null,
    { x: still.x + still.width / 2, y: still.y + still.height / 2 },
  );
  expect(middle).toBe(true);

  // A tap on a marked tile ends its highlight at once.
  await front.getByRole('button', { name: 'Refresh snapshot' }).click();
  await expect(front).not.toHaveAttribute('data-highlight', /.*/);
  await page.context().close();
});

test('Settings > Cameras: a Highlights row per camera; a switched-off highlight is not drawn for any viewer', async ({ browser, request }) => {
  const { page, hub } = await openWithHubSocket(browser, 'admin', '/settings');
  const row = page.getByTestId('highlights-front');
  await expect(row).toBeVisible();
  await expect(row.getByLabel('Movement now highlight seconds')).toHaveValue('30');
  await expect(row.getByLabel('Doorbell press highlight on')).toHaveCount(0); // only a doorbell camera has the press
  await expect(page.getByTestId('highlights-doorbell').getByLabel('Doorbell press highlight on')).toBeChecked();

  await row.getByLabel('Movement now highlight on').uncheck();
  await row.getByLabel('New clip highlight seconds').fill('90');
  await page.getByTestId('highlights-doorbell').getByLabel('Doorbell press highlight seconds').fill('45');
  await page.getByText(/unsaved changes?/).click();
  await expect(page.getByText('front: movement now highlight off')).toBeVisible();
  await page.getByTestId('highlights-front').scrollIntoViewIfNeeded();
  await page.screenshot({ path: shot('20-cameras-highlights-settings'), fullPage: true });
  await page.getByTestId('save-cameras').click();
  await expect(page.getByText('Saved. The display shows the change within a few seconds.')).toBeVisible();

  // A viewer can read the result on the camera list (GET /config is admin-only), and the display gets the same.
  const viewerCams = (await (await request.get('/api/v1/cameras', { headers: IDENTITY.viewer })).json()).cameras as { id: string; hl: Hl }[];
  expect((await request.get('/api/v1/config', { headers: IDENTITY.viewer })).status()).toBe(403);
  expect(viewerCams.find((c) => c.id === 'front')!.hl).toEqual({ bell_s: 0, mov_s: 0, clip_s: 90 });
  expect(viewerCams.find((c) => c.id === 'doorbell')!.hl).toEqual({ bell_s: 45, mov_s: 30, clip_s: 30 });
  void hub;
  await page.context().close();

  const viewer = await openWithHubSocket(browser, 'viewer', '/');
  await expect(viewer.page.getByTestId('tile-front')).toBeVisible();
  viewer.hub().send(JSON.stringify({ t: 'motion', camera: 'front', ts: nowS() }));
  viewer.hub().send(JSON.stringify({ t: 'event', event: 'ev_e2e_c9', kind: 'motion', camera: 'front', ts: nowS() - 5, src: 'clip', fresh: true }));
  await expect(viewer.page.getByTestId('tile-front')).toHaveAttribute('data-highlight', 'clip'); // movement is off; the clip is on
  viewer.hub().send(JSON.stringify({ t: 'doorbell', camera: 'doorbell', ts: nowS() }));
  await expect(viewer.page.getByTestId('tile-doorbell')).toHaveAttribute('data-highlight', 'doorbell');
  await viewer.page.context().close();

  // Put the camera list back as the other tests expect it.
  await setCameras(request, (cams) => {
    for (const c of cams) {
      c.highlights = { doorbell: { on: true, s: 30 }, motion: { on: true, s: 30 }, clip: { on: true, s: 30 } };
      if (c.id === 'doorbell') c.type = 'camera';
    }
  });
});
