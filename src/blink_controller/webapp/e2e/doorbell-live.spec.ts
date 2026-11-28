// A doorbell press and live view (2026-11-28) in a real browser against the real hub: the toast's
// Watch live, and "Open live view when the doorbell is pressed" with its countdown and the way back.
// The hub here has no Blink, so the test plays the hub's part where Blink would be: it puts the
// doorbell and live messages on the page's socket (routeWebSocket), answers POST /live itself and
// gives the video socket nothing. The limit the page counts down comes from the hub's real /me.
// Screenshots 32 to 36.

import { expect, test, type Browser, type Page, type WebSocketRoute } from '@playwright/test';
import { IDENTITY, pageErrors, proxyUrl, shot } from './hub';

test.describe.configure({ mode: 'serial' });

test.afterEach(() => {
  expect(pageErrors, 'script errors in the page').toEqual([]);
});

const admin = { headers: IDENTITY.admin };
const nowS = () => Math.floor(Date.now() / 1000);
const SID = 'lv_e2e_door';

/** A viewer page whose hub socket the test speaks into, with POST /live and the video socket played by the test. */
async function openViewer(browser: Browser, path: string): Promise<{ page: Page; hub: () => WebSocketRoute; posts: string[] }> {
  const ctx = await browser.newContext({ baseURL: proxyUrl('viewer'), viewport: { width: 1280, height: 900 } });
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
  // The video socket: open, silent (no camera here).
  await page.routeWebSocket(/\/api\/v1\/live\/[^/]+\/ts$/, () => undefined);
  const posts: string[] = [];
  await page.route(/\/api\/v1\/live(\/[^/?]+)?$/, async (r) => {
    const req = r.request();
    if (req.method() === 'POST') {
      posts.push(req.postData() ?? '');
      const camera = (JSON.parse(req.postData() ?? '{}') as { camera?: string }).camera ?? 'doorbell';
      await r.fulfill({
        status: 201,
        contentType: 'application/json',
        body: JSON.stringify({ sid: SID, camera, camera_name: 'Doorbell', state: 'starting', reason: '', detail: '', remaining_s: null, cap_s: 300, ts_ws: `/api/v1/live/${SID}/ts` }),
      });
    } else if (req.method() === 'DELETE') {
      await r.fulfill({ status: 204 });
    } else {
      await r.continue();
    }
  });
  await page.goto(path);
  await expect(page.getByTestId('live-status').first()).toHaveAttribute('data-status', 'open');
  return { page, hub: () => route!, posts };
}

async function patchConfig(request: import('@playwright/test').APIRequestContext, edit: (system: Record<string, unknown> & { cameras: Record<string, unknown>[] }) => Record<string, unknown>) {
  const res = await request.get('/api/v1/config', admin);
  const etag = res.headers().etag!;
  const system = (await res.json()).config.system;
  const out = await request.patch('/api/v1/config', { headers: { ...IDENTITY.admin, 'If-Match': etag }, data: { system: edit(system) } });
  expect(out.status()).toBe(200);
}

const setDoorbellType = (type: 'doorbell' | 'camera') => (system: { cameras: Record<string, unknown>[] }) => {
  const cams = structuredClone(system.cameras);
  for (const c of cams) if (c.id === 'doorbell') c.type = type;
  return { cameras: cams };
};

function streaming(hub: WebSocketRoute) {
  hub.send(JSON.stringify({ t: 'live', sid: SID, camera: 'doorbell', state: 'streaming', reason: '', detail: null, remaining_s: 290 }));
}

test('a doorbell press: toast, Watch live opens the doorbell live view over the page', async ({ browser, request }) => {
  await patchConfig(request, setDoorbellType('doorbell'));
  const { page, hub, posts } = await openViewer(browser, '/events');
  await expect(page.getByRole('heading', { name: 'Events' })).toBeVisible();

  hub().send(JSON.stringify({ t: 'doorbell', camera: 'doorbell', ts: nowS(), event: 'ev_e2e_bell1' }));
  const toast = page.getByTestId('toast');
  await expect(toast).toContainText('Doorbell at Doorbell');
  const watch = toast.getByRole('button', { name: 'Watch live: Doorbell' });
  await expect(watch).toBeVisible();
  await page.screenshot({ path: shot('32-doorbell-toast-watch-live') });

  await watch.click();
  const dialog = page.getByRole('dialog', { name: 'Live view: Doorbell' });
  await expect(dialog).toBeVisible();
  expect(posts.map((p) => JSON.parse(p))).toEqual([{ camera: 'doorbell' }]);
  streaming(hub());
  await expect(dialog.getByTestId('live-status')).toHaveText(/Live · 4:\d\d left/);
  await expect(dialog.getByTestId('live-auto')).toHaveCount(0); // opened by hand: no countdown
  await expect(toast).toBeVisible(); // the toast stays
  await page.screenshot({ path: shot('33-doorbell-watch-live-open') });

  await dialog.getByRole('button', { name: 'Stop' }).click();
  await expect(dialog).toHaveCount(0);
  await expect(page).toHaveURL(/\/events$/);
  await page.context().close();
});

test('auto-open: a press opens live view, counts down from the picture, closes and goes back to the page', async ({ browser, request }) => {
  await patchConfig(request, () => ({ live: { doorbell_s: 15 } }));
  // A viewer reads the limit on /me (GET /config is admin-only).
  const me = await (await request.get('/api/v1/me', { headers: IDENTITY.viewer })).json();
  expect(me.live_doorbell_s).toBe(15);
  expect((await request.get('/api/v1/config', { headers: IDENTITY.viewer })).status()).toBe(403);

  const { page, hub, posts } = await openViewer(browser, '/');
  // This browser's switch, in the bell menu (off until ticked).
  await page.locator('.alert-menu > summary').click();
  const box = page.getByRole('checkbox', { name: 'Open live view when the doorbell is pressed' });
  await expect(box).not.toBeChecked();
  await box.check();
  await expect(page.getByText(/closes by itself 15 s after the/)).toBeVisible();
  await page.screenshot({ path: shot('34-doorbell-auto-live-setting') });
  await page.locator('.alert-menu > summary').click();

  // The person is on Events when the doorbell rings.
  await page.getByRole('navigation', { name: 'Main' }).getByRole('link', { name: 'Events' }).click();
  await expect(page.getByRole('heading', { name: 'Events' })).toBeVisible();
  hub().send(JSON.stringify({ t: 'doorbell', camera: 'doorbell', ts: nowS(), event: 'ev_e2e_bell2' }));
  const dialog = page.getByRole('dialog', { name: 'Live view: Doorbell' });
  await expect(dialog).toBeVisible();
  await expect(dialog.getByTestId('live-auto')).toHaveText('Opened by the doorbell - closes 15 s after the picture starts');
  await expect.poll(() => posts.length).toBe(1);
  await expect(page.getByTestId('toast')).toContainText('Doorbell at Doorbell');

  streaming(hub());
  await expect(dialog.getByTestId('live-auto')).toHaveText(/Opened by the doorbell - closes in 1[0-5] s/);
  await page.screenshot({ path: shot('35-doorbell-auto-open-countdown') });

  // The back button moves the page underneath; the view stays, and when it closes by itself the page is Events again.
  await page.goBack();
  await expect(page).toHaveURL(/\/$/);
  await expect(dialog).toBeVisible();
  await expect(dialog).toHaveCount(0, { timeout: 25_000 });
  await expect(page).toHaveURL(/\/events$/);
  await expect(page.getByRole('heading', { name: 'Events' })).toBeVisible();
  await page.screenshot({ path: shot('36-doorbell-auto-closed-back-on-events') });

  // A second press inside the dedupe window does not open it again.
  hub().send(JSON.stringify({ t: 'doorbell', camera: 'doorbell', ts: nowS(), event: 'ev_e2e_bell3' }));
  await expect(page.getByTestId('toast').first()).toBeVisible();
  await page.waitForTimeout(1000);
  await expect(dialog).toHaveCount(0);
  expect(posts).toHaveLength(1);
  await page.context().close();
});

test('put the configuration back', async ({ request }) => {
  await patchConfig(request, () => ({ live: { doorbell_s: 60 } }));
  await patchConfig(request, setDoorbellType('camera'));
});
