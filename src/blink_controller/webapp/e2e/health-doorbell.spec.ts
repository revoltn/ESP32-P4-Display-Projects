// The health watch (plan 5.2) and a doorbell press whose picture arrives after its text (plan 5.1), in a real
// browser against the real hub. The hub here has no Blink and no detection model, so GET /health answers with the
// hub's real checks (the detector is missing, Blink and push are unknown, the display was seen by the simulator).
// Where Blink would be, the test plays the hub's part on the page's socket (routeWebSocket): the health message, and
// the press's doorbell, alert and event_updated messages; the press's event is answered by the test with a real
// still from the hub, so the picture the toast shows is a real one. Screenshots 40 to 44.

import { expect, test, type Browser, type Page, type WebSocketRoute } from '@playwright/test';
import { IDENTITY, openAs, pageErrors, proxyUrl, shot } from './hub';

test.describe.configure({ mode: 'serial' });

test.afterEach(() => {
  expect(pageErrors, 'script errors in the page').toEqual([]);
});

const nowS = () => Math.floor(Date.now() / 1000);
const CHECKS = ['display_offline', 'drive_removed', 'no_clips', 'blink_signin', 'push', 'battery', 'share_space', 'card_space', 'detector', 'wifi'];

/** A viewer page whose hub socket the test can speak into (the hub's own messages still arrive). */
async function openViewer(browser: Browser, path: string): Promise<{ page: Page; hub: () => WebSocketRoute }> {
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
  await page.goto(path);
  await expect(page.getByTestId('live-status').first()).toHaveAttribute('data-status', 'open');
  return { page, hub: () => route! };
}

test('the shield in the header and the Health card on the System page, for a viewer', async ({ browser, request }) => {
  const res = await request.get('/api/v1/health', { headers: IDENTITY.viewer });
  expect(res.status()).toBe(200);
  const body = (await res.json()) as { level: string; checks: { id: string; level: string; text: string }[] };
  expect(body.checks.map((c) => c.id)).toEqual(CHECKS);
  // The simulator reports sd.free_mb (the real display does not yet: then the check is unknown and says so).
  const card = body.checks.find((c) => c.id === 'card_space')!;
  expect(['ok', 'unknown']).toContain(card.level);

  const page = await openAs(browser, 'viewer', '/');
  const shield = page.getByTestId('health-shield');
  await expect(shield).toHaveAttribute('data-level', body.level);
  await expect(shield).toHaveAttribute('title', /^Health: /);
  await shield.hover();
  await page.screenshot({ path: shot('40-health-shield-in-header') });

  await shield.click();
  await expect(page).toHaveURL(/\/system#health$/);
  const healthCard = page.getByTestId('health-card');
  await expect(healthCard).toBeVisible();
  await expect(healthCard.locator('.health-row')).toHaveCount(10);
  await expect(page.getByTestId('health-card_space')).toContainText(card.text);
  await expect(page.getByTestId('health-card_space')).toHaveAttribute('data-level', card.level);
  await expect(page.getByTestId('health-blink_signin')).toContainText('Blink is not set up on this hub.');
  await healthCard.scrollIntoViewIfNeeded();
  await healthCard.screenshot({ path: shot('41-health-card-on-system-page') });
  await page.context().close();
});

test('a health change is a quiet notice that leads to the Health card', async ({ browser }) => {
  const { page, hub } = await openViewer(browser, '/');
  hub().send(JSON.stringify({ t: 'health', check: 'drive_removed', level: 'bad', was: 'ok', ts: nowS(),
    text: "Blink reported the Sync Module's USB drive removed 0 min ago: clips are not being saved to it." }));
  const toast = page.getByTestId('toast');
  await expect(toast).toHaveAttribute('data-kind', 'health');
  await expect(toast).toContainText('Drive removed');
  await expect(toast).toContainText('clips are not being saved to it');
  await expect(toast.getByTestId('toast-watch')).toHaveCount(0);
  await page.screenshot({ path: shot('42-health-notice-drive-removed') });
  await toast.getByRole('link').click();
  await expect(page).toHaveURL(/\/system#health$/);
  await expect(page.getByTestId('health-card')).toBeVisible();
  await page.context().close();
});

test('a doorbell press: the text toast at once, then its picture when it arrives', async ({ browser, request }) => {
  // A real picture from the hub stands in for the doorbell's snapshot.
  const list = await (await request.get('/api/v1/events?limit=50', { headers: IDENTITY.admin })).json();
  const withStill = (list.events as { stills: { id: string }[] }[]).find((e) => e.stills.length > 0);
  expect(withStill, 'an event with a still from the simulator').toBeTruthy();
  const stillId = withStill!.stills[0]!.id;

  const { page, hub } = await openViewer(browser, '/events');
  const press = 'ev_e2e_press_picture';
  let arrived = false;
  await page.route(new RegExp(`/api/v1/events/${press}$`), (r) =>
    r.fulfill({
      status: 200,
      contentType: 'application/json',
      body: JSON.stringify({
        id: press, kind: 'doorbell', camera_id: 'doorbell', source: 'push', ts: nowS(), start: null, end: null, start_local: null,
        clip: null, thumb_url: null, analysis: null, labels: [], severity: 'alert', notifications: [], reviewed: false, reviewed_by: [],
        unread: true, retain_until: null, pinned: false, code: null, message: null,
        stills: arrived ? [{ id: stillId, t_s: null, role: 'best', width: 1280, height: 720, url: `/api/v1/stills/${stillId}` }] : [],
        data: arrived ? { picture: { state: 'sent', source: 'snapshot', arrived_s: 8.2 } } : { picture: { state: 'requested' } },
      }),
    }),
  );

  const ts = nowS();
  hub().send(JSON.stringify({ t: 'doorbell', camera: 'doorbell', ts, event: press }));
  hub().send(JSON.stringify({ t: 'alert', camera: 'doorbell', kind: 'doorbell', ts, event: press, title: 'Doorbell at Doorbell', rule: 'door' }));
  const toast = page.getByTestId('toast');
  await expect(toast).toHaveCount(1);
  await expect(toast).toContainText('Doorbell at Doorbell');
  await expect(toast.locator('img')).toHaveCount(0); // the text did not wait for the picture
  await page.screenshot({ path: shot('43-doorbell-press-text-first') });

  arrived = true;
  hub().send(JSON.stringify({ t: 'event_updated', event: press, change: 'stills' }));
  const img = toast.locator('img');
  await expect(img).toHaveAttribute('src', new RegExp(`/api/v1/stills/${stillId}\\?`));
  await expect.poll(() => img.evaluate((el) => (el as HTMLImageElement).naturalWidth)).toBeGreaterThan(0);
  await expect(toast).toHaveCount(1); // the same toast, now with the picture
  await expect(toast.getByTestId('toast-watch')).toBeVisible();
  await page.screenshot({ path: shot('44-doorbell-press-picture-arrived') });
  await page.context().close();
});
