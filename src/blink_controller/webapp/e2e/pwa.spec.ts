// The installable, offline app and phone notifications (kents_plan_v02 section 1) in a real browser against the
// real hub: the manifest and the worker are served right and the worker takes control; an offline reload opens
// the app with Home and Timeline from this device's copy and the offline banner; an action taken offline waits
// and is sent when the hub is back; the Notifications page; phone-width screenshots.
//
// No real push service is ever contacted. The browser's PushManager is replaced in the page by a stand-in that
// hands out a subscription whose endpoint is a fake push service started here on 127.0.0.1 (the hub accepts it
// only because the e2e hub runs with BLINK_HUB_WEBPUSH_TEST_HOSTS=127.0.0.1). A push "arriving" is simulated by
// dispatching it to the worker over the DevTools protocol (ServiceWorker.deliverPushMessage). What that does NOT
// prove: that a browser vendor's push service delivers it, that the browser decrypts the hub's message, that a
// locked Android phone shows it, or that the picture loads there. Those are live checks with a real phone.

import { generateKeyPairSync, randomBytes } from 'node:crypto';
import http from 'node:http';
import { expect, test, type BrowserContext, type Page } from '@playwright/test';
import { IDENTITY, openAs, pageErrors, proxyUrl, shot, watch } from './hub';

test.describe.configure({ mode: 'serial' });

test.afterEach(() => {
  // Going offline on purpose makes the browser log the live socket's failed reconnects: expected here, not a script error.
  const offline = /ERR_INTERNET_DISCONNECTED/;
  for (let i = pageErrors.length - 1; i >= 0; i -= 1) if (offline.test(pageErrors[i]!)) pageErrors.splice(i, 1);
  expect(pageErrors, 'script errors in the page').toEqual([]);
});

const PHONE = { viewport: { width: 390, height: 844 }, deviceScaleFactor: 2, isMobile: true, hasTouch: true };
const SMALL = { viewport: { width: 360, height: 760 }, deviceScaleFactor: 2, isMobile: true, hasTouch: true };

// ---- a fake push service, and a page whose PushManager subscribes to it ---------------------------------------

interface Received {
  path: string;
  headers: http.IncomingHttpHeaders;
  bytes: number;
}
let pushService: http.Server;
let pushBase = '';
const received: Received[] = [];

test.beforeAll(async () => {
  pushService = http.createServer((req, res) => {
    const chunks: Buffer[] = [];
    req.on('data', (c: Buffer) => chunks.push(c));
    req.on('end', () => {
      received.push({ path: req.url ?? '', headers: req.headers, bytes: Buffer.concat(chunks).length });
      res.writeHead(201).end();
    });
  });
  await new Promise<void>((resolve) => pushService.listen(0, '127.0.0.1', resolve));
  const port = (pushService.address() as { port: number }).port;
  pushBase = `http://127.0.0.1:${port}`;
});

test.afterAll(async () => {
  await new Promise<void>((resolve) => pushService.close(() => resolve()));
});

function b64url(buf: Buffer): string {
  return buf.toString('base64').replace(/\+/g, '-').replace(/\//g, '_').replace(/=+$/, '');
}

/** A subscription the hub will accept: a real P-256 point and auth secret, the endpoint on the fake service. */
function fakeSubscription(name: string) {
  const { publicKey } = generateKeyPairSync('ec', { namedCurve: 'prime256v1' });
  const jwk = publicKey.export({ format: 'jwk' }) as { x: string; y: string };
  const raw = Buffer.concat([Buffer.from([4]), Buffer.from(jwk.x, 'base64url'), Buffer.from(jwk.y, 'base64url')]);
  return { endpoint: `${pushBase}/push/${name}`, p256dh: b64url(raw), auth: b64url(randomBytes(16)) };
}

/** Replace PushManager in the page (not in the worker) before any script runs. */
async function stubPush(ctx: BrowserContext, sub: ReturnType<typeof fakeSubscription>) {
  await ctx.addInitScript((s) => {
    // Kept across reloads like a real subscription (the stand-in lives in the page, which a reload starts again).
    const saved = localStorage.getItem('e2e-push-key');
    const make = (key: ArrayBuffer | null) => ({
      endpoint: s.endpoint,
      expirationTime: null,
      options: { applicationServerKey: key, userVisibleOnly: true },
      toJSON: () => ({ endpoint: s.endpoint, expirationTime: null, keys: { p256dh: s.p256dh, auth: s.auth } }),
      unsubscribe: async () => {
        current = null;
        localStorage.removeItem('e2e-push-key');
        return true;
      },
    });
    let current: unknown = saved ? make(new Uint8Array(JSON.parse(saved) as number[]).buffer) : null;
    const proto = (window as unknown as { PushManager?: { prototype: Record<string, unknown> } }).PushManager?.prototype;
    if (!proto) return;
    proto.getSubscription = async () => current;
    proto.subscribe = async (opts: { applicationServerKey: Uint8Array }) => {
      const key = opts.applicationServerKey;
      current = make(key.buffer.slice(key.byteOffset, key.byteOffset + key.byteLength) as ArrayBuffer);
      localStorage.setItem('e2e-push-key', JSON.stringify(Array.from(key)));
      return current;
    };
  }, sub);
}

async function controlled(page: Page) {
  await page.waitForFunction(() => navigator.serviceWorker?.controller !== null && navigator.serviceWorker?.controller !== undefined, null, { timeout: 30_000 });
}

async function imagesLoaded(page: Page, selector: string) {
  await expect
    .poll(() => page.evaluate((sel) => [...document.querySelectorAll<HTMLImageElement>(sel)].length > 0 && [...document.querySelectorAll<HTMLImageElement>(sel)].every((i) => i.complete && i.naturalWidth > 0), selector))
    .toBe(true);
}

// ---- the files ---------------------------------------------------------------------------------------------

test('the manifest and the worker are served with the right types and caching', async ({ request }) => {
  const manifest = await request.get('/manifest.webmanifest', { headers: IDENTITY.viewer });
  expect(manifest.status()).toBe(200);
  expect(manifest.headers()['content-type']).toContain('application/manifest+json');
  const doc = (await manifest.json()) as { display: string; start_url: string; scope: string; icons: { purpose: string; sizes: string }[]; shortcuts: { url: string }[] };
  expect(doc).toMatchObject({ display: 'standalone', start_url: '/', scope: '/' });
  expect(doc.icons.map((i) => `${i.sizes}/${i.purpose}`)).toEqual(['192x192/any', '512x512/any', '512x512/maskable']);
  expect(doc.shortcuts.map((s) => s.url)).toEqual(['/timeline', '/']);
  for (const icon of ['/icons/icon-192.png', '/icons/icon-512.png', '/icons/maskable-512.png', '/icons/apple-touch-icon.png', '/icons/badge-96.png']) {
    const res = await request.get(icon, { headers: IDENTITY.viewer });
    expect(res.status(), icon).toBe(200);
    expect(res.headers()['content-type']).toBe('image/png');
  }
  const sw = await request.get('/sw.js', { headers: IDENTITY.viewer });
  expect(sw.status()).toBe(200);
  expect(sw.headers()['content-type']).toMatch(/javascript/);
  expect(sw.headers()['service-worker-allowed']).toBe('/');
  expect(sw.headers()['cache-control']).toBe('no-cache');
  const text = await sw.text();
  expect(text).toMatch(/blink-shell-[0-9a-f]{12}/);
  expect(text).not.toMatch(/https?:\/\/(?!www\.w3\.org)/); // the worker talks to nobody but its own site
  // Behind the proxy only, like everything else.
  expect((await request.get('/sw.js')).status()).toBe(401);
  const html = await (await request.get('/', { headers: IDENTITY.viewer })).text();
  expect(html).toContain('<link rel="manifest" href="/manifest.webmanifest" crossorigin="use-credentials"');
  expect(html).toContain('name="theme-color"');
  expect(html).toContain('rel="apple-touch-icon"');
});

test('the worker takes control, and the app opens offline with Home and Timeline as last seen', async ({ browser }) => {
  const page = await openAs(browser, 'viewer', '/', PHONE);
  const ctx = page.context();
  await controlled(page);
  await expect(page.getByTestId('bottom-nav')).toBeVisible();
  await expect(page.getByRole('navigation', { name: 'Main', exact: true })).toBeHidden();
  // Through the worker now: the pictures are kept as they load.
  await page.reload();
  await expect(page.getByTestId(/^tile-/)).toHaveCount(4);
  await imagesLoaded(page, '.tile img');
  await page.screenshot({ path: shot('60-home-phone'), fullPage: false });
  await page.getByTestId('bottom-nav').getByRole('link', { name: 'Timeline' }).click();
  await expect(page.locator('.tl-track')).toHaveCount(4);
  await page.screenshot({ path: shot('61-timeline-phone'), fullPage: false });
  await page.getByTestId('bottom-nav').getByRole('link', { name: 'Events' }).click();
  await expect(page.getByTestId('event-row').first()).toBeVisible();
  await imagesLoaded(page, '.event-thumb img');
  await page.getByTestId('bottom-nav').getByRole('link', { name: 'Cameras' }).click();
  await expect(page.getByTestId(/^tile-/)).toHaveCount(4);

  // No network at all: a reload still opens the app, from this device.
  await ctx.setOffline(true);
  await page.reload();
  await expect(page.getByTestId(/^tile-/)).toHaveCount(4);
  const banner = page.getByTestId('offline-banner');
  await expect(banner).toContainText('Offline.');
  await expect(banner).toContainText(/as of Today \d\d:\d\d/);
  await imagesLoaded(page, '.tile img'); // the pictures too
  // Live view and snapshots say they need the hub.
  await page.getByTestId('tile-front').getByRole('button', { name: 'Live', exact: true }).click();
  await expect(page.getByTestId('tile-front').getByText('Live view comes from the hub, which cannot be reached now.')).toBeVisible();
  await page.screenshot({ path: shot('64-home-offline-phone'), fullPage: false });

  await page.getByTestId('bottom-nav').getByRole('link', { name: 'Timeline' }).click();
  await expect(page.locator('.tl-track')).toHaveCount(4);
  await expect(page.locator('.tl-bar').first()).toBeVisible();
  await expect(page.getByTestId('offline-banner')).toBeVisible();
  await page.screenshot({ path: shot('65-timeline-offline-phone'), fullPage: false });

  await page.getByTestId('bottom-nav').getByRole('link', { name: 'Events' }).click();
  await expect(page.getByTestId('event-row').first()).toBeVisible();
  await imagesLoaded(page, '.event-thumb img');

  // A deep link typed (or a notification tapped) while offline opens too.
  await page.goto('/timeline');
  await expect(page.locator('.tl-track')).toHaveCount(4);
  await ctx.setOffline(false);
  await ctx.close();
});

test('an action taken offline waits, is shown as waiting, and is sent in order when the hub is back', async ({ browser, request }) => {
  const list = (await (await request.get('/api/v1/events?limit=3', { headers: IDENTITY.viewer })).json()) as { events: { id: string }[] };
  const id = list.events[0]!.id;
  const page = await openAs(browser, 'viewer', `/events/${id}`, PHONE);
  const ctx = page.context();
  await controlled(page);
  await page.reload();
  await expect(page.getByTestId('review')).toHaveText('Mark as new'); // opening it marked it reviewed
  await page.screenshot({ path: shot('62-event-phone'), fullPage: false });
  const reviewers = async () =>
    ((await (await request.get(`/api/v1/events/${id}`, { headers: IDENTITY.viewer })).json()) as { reviewed_by: string[] }).reviewed_by;
  expect(await reviewers()).toContain('kim');

  await ctx.setOffline(true);
  await page.getByTestId('review').click();
  await expect(page.getByTestId('review')).toHaveText('Mark reviewed'); // shown at once
  await expect(page.getByTestId('outbox-waiting')).toContainText('Waiting to send (1)');
  await page.getByTestId('review').click();
  await expect(page.getByTestId('outbox-waiting')).toContainText('Waiting to send (2)');
  await page.getByTestId('review').click();
  await expect(page.getByTestId('outbox-waiting')).toContainText('Waiting to send (3)');
  await expect(page.getByTestId('clip-offline')).toBeVisible();
  await page.screenshot({ path: shot('66-event-offline-waiting-phone'), fullPage: false });
  expect(await reviewers()).toContain('kim'); // nothing reached the hub

  await ctx.setOffline(false);
  await page.evaluate(() => window.dispatchEvent(new Event('online')));
  await expect(page.getByTestId('outbox-waiting')).toHaveCount(0, { timeout: 40_000 });
  // Sent in order: new, reviewed, new.
  await expect.poll(reviewers).not.toContain('kim');
  await ctx.close();
});

test('notifications: the states of this device, turning on, a test to a fake push service, and a simulated push', async ({ browser }) => {
  const sub = fakeSubscription(`e2e-${Date.now()}`);
  const ctx = await browser.newContext({ ...PHONE, baseURL: proxyUrl('viewer') });
  await stubPush(ctx, sub);
  const page = await ctx.newPage();
  await watch(page, '/notifications'); // script errors, console errors and CSP violations
  await page.goto('/notifications');
  await controlled(page);
  const card = page.getByTestId('this-device');

  // Not allowed yet: the page asks only when the button is pressed. Playwright cannot answer a real prompt, so
  // the permission is granted to the context first (the browser then does not ask).
  await expect(card).toHaveAttribute('data-state', 'off');
  await expect(page.getByTestId('install-help')).toBeVisible();
  await page.screenshot({ path: shot('63-notifications-off-phone'), fullPage: false });
  await ctx.grantPermissions(['notifications']);
  await page.getByTestId('push-enable').click();
  await expect(card).toHaveAttribute('data-state', 'on');
  await expect(page.getByTestId('push-device')).toHaveCount(1);
  await expect(page.getByTestId('push-device')).toContainText('this device');

  // A test: the hub encrypts and posts to the fake push service on loopback.
  received.length = 0;
  await page.getByTestId('push-test').click();
  await expect(page.getByTestId('push-tested')).toContainText('Sent to 1 of your devices');
  expect(received).toHaveLength(1);
  expect(received[0]!.path).toBe(new URL(sub.endpoint).pathname);
  expect(received[0]!.headers['content-encoding']).toBe('aes128gcm');
  expect(received[0]!.headers.authorization).toMatch(/^vapid t=.+,k=.+/);
  expect(received[0]!.headers.urgency).toBe('normal');
  expect(received[0]!.bytes).toBeGreaterThan(100);

  // Preferences.
  await page.getByTestId('kind-vehicle').check();
  await page.getByTestId('quiet-on').check();
  await page.getByTestId('prefs-save').click();
  await expect(page.getByText('Saved.')).toBeVisible();

  // A push as the worker would get it (unencrypted, straight to the worker): it shows the notification and keeps it
  // in this device's list, readable offline.
  const cdp = await ctx.newCDPSession(page);
  const regs: { registrationId: string; scopeURL: string }[] = [];
  cdp.on('ServiceWorker.workerRegistrationUpdated', (e: { registrations: { registrationId: string; scopeURL: string }[] }) => regs.push(...e.registrations));
  await cdp.send('ServiceWorker.enable');
  await expect.poll(() => regs.length).toBeGreaterThan(0);
  const origin = new URL(proxyUrl('viewer')).origin;
  const data = JSON.stringify({ v: 1, kind: 'doorbell', title: 'Doorbell: someone is at Front', body: 'Pressed at 10:00', tag: 'event:sim', url: '/timeline', ts: Math.floor(Date.now() / 1000), snooze: 'camera:front' });
  await cdp.send('ServiceWorker.deliverPushMessage', { origin, registrationId: (regs.find((r) => r.scopeURL === `${origin}/`) ?? regs[0]!).registrationId, data });
  await expect(page.getByTestId('notes-history')).toContainText('Doorbell: someone is at Front', { timeout: 15_000 });
  const shown = await page.evaluate(async () => (await (await navigator.serviceWorker.ready).getNotifications()).map((n) => ({ title: n.title, tag: n.tag, actions: (n as unknown as { actions: { title: string }[] }).actions.map((a) => a.title) })));
  expect(shown).toContainEqual({ title: 'Doorbell: someone is at Front', tag: 'event:sim', actions: ['Open', 'Snooze 1 hour'] });
  await cdp.send('ServiceWorker.disable');
  await cdp.detach();
  await page.screenshot({ path: shot('67-notifications-on-phone'), fullPage: false });

  // Offline, the list is still there.
  await ctx.setOffline(true);
  await page.reload();
  await expect(page.getByTestId('notes-history')).toContainText('Doorbell: someone is at Front');
  await expect(page.getByText('Needs the hub')).toBeVisible();
  await ctx.setOffline(false);

  // Off again: the hub forgets the device.
  await page.reload();
  await expect(card).toHaveAttribute('data-state', 'on');
  await page.getByTestId('push-disable').click();
  await expect(card).toHaveAttribute('data-state', 'off');
  await ctx.close();
});

test('blocked by the browser: the page says where to allow it', async ({ browser }) => {
  const ctx = await browser.newContext({ ...SMALL, baseURL: proxyUrl('viewer') });
  const page = await ctx.newPage();
  await watch(page, '/notifications (blocked)');
  // Emulate a "blocked" answer: Playwright cannot deny a permission, so the page sees denied through Notification.permission.
  await ctx.addInitScript(() => Object.defineProperty(Notification, 'permission', { get: () => 'denied' }));
  await page.goto('/notifications');
  await expect(page.getByTestId('this-device')).toHaveAttribute('data-state', 'blocked');
  await expect(page.getByTestId('this-device')).toContainText('App info');
  await page.screenshot({ path: shot('68-notifications-blocked-360'), fullPage: false });
  await ctx.close();
});

test('phone layout: the bottom bar, its More sheet and the bell menu at 360 px', async ({ browser }) => {
  const page = await openAs(browser, 'admin', '/', SMALL);
  await expect(page.getByTestId('bottom-nav')).toBeVisible();
  await expect.poll(() => page.evaluate(() => document.documentElement.scrollWidth)).toBeLessThanOrEqual(360); // not wider than the phone (a wider page makes the phone zoom out)
  // Every control in the bar is thumb-sized.
  const sizes = await page.getByTestId('bottom-nav').locator('.bnav-item').evaluateAll((els) => els.map((e) => e.getBoundingClientRect().height));
  expect(Math.min(...sizes)).toBeGreaterThanOrEqual(44);
  // The first tap anywhere enables sound; nothing may move under the finger when it does.
  const top = () => page.evaluate(() => document.querySelector('main')!.getBoundingClientRect().top);
  const before = await top();
  await page.locator('h1').first().click();
  await page.waitForTimeout(300);
  expect(await top()).toBe(before);
  await page.getByTestId('bottom-nav').getByText('More').click();
  await expect(page.getByRole('menuitem', { name: 'Settings' })).toBeVisible();
  await page.screenshot({ path: shot('69-more-sheet-360'), fullPage: false });
  await page.getByRole('menuitem', { name: 'System' }).click();
  await expect(page).toHaveURL(/\/system$/);
  await page.locator('.alert-menu > summary').click();
  await expect(page.getByTestId('menu-app')).toContainText('Notifications on this device');
  const panel = await page.locator('.alert-menu-panel').boundingBox();
  expect(panel!.x).toBeGreaterThanOrEqual(0);
  expect(panel!.x + panel!.width).toBeLessThanOrEqual(360);
  await page.screenshot({ path: shot('70-bell-menu-360'), fullPage: false });
  for (const path of ['/timeline', '/events', '/notifications', '/system']) {
    await page.goto(path);
    await expect.poll(() => page.evaluate(() => document.documentElement.scrollWidth), path).toBeLessThanOrEqual(360);
  }
  await page.context().close();
});

test('desktop: no bottom bar; the Notifications page in the wide layout', async ({ browser }) => {
  const page = await openAs(browser, 'admin', '/notifications');
  await expect(page.getByRole('heading', { name: 'Notifications', level: 1 })).toBeVisible();
  await expect(page.getByTestId('bottom-nav')).toHaveCount(0);
  await expect(page.getByTestId('everyone-devices')).toBeVisible();
  await page.screenshot({ path: shot('71-notifications-desktop'), fullPage: true });
  await page.context().close();
});
