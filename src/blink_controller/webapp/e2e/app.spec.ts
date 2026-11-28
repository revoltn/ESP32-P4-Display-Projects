import { readFileSync } from 'node:fs';
import { expect, test, type Page } from '@playwright/test';
import { addClipToCard, IDENTITY, openAs, pageErrors, runSimulator, shot, state } from './hub';

test.describe.configure({ mode: 'serial' });

test.afterEach(() => {
  expect(pageErrors, 'script errors in the page').toEqual([]);
});

const PHONE = { viewport: { width: 390, height: 844 }, deviceScaleFactor: 2, isMobile: true, hasTouch: true };

/** HH:MM of a UTC time in Brisbane, computed here, independent of any browser. */
function brisbaneHm(utcIso: string): string {
  return new Intl.DateTimeFormat('en-GB', { timeZone: 'Australia/Brisbane', hour: '2-digit', minute: '2-digit', hourCycle: 'h23' }).format(new Date(utcIso));
}

async function liveOpen(page: Page) {
  await expect(page.getByTestId('live-status')).toHaveAttribute('data-status', 'open');
}

test('the hub serves the app, deep links and the API from one origin', async ({ request }) => {
  for (const path of ['/', '/events/some-event-id', '/settings/displays', '/system']) {
    const res = await request.get(path, { headers: IDENTITY.viewer });
    expect(res.status(), path).toBe(200);
    expect(res.headers()['content-type']).toContain('text/html');
    expect(await res.text()).toContain('<div id="root"></div>');
  }
  const html = await (await request.get('/', { headers: IDENTITY.viewer })).text();
  const script = /<script type="module" crossorigin src="([^"]+)"/.exec(html)?.[1];
  expect(script).toMatch(/^\/assets\/.+\.js$/);
  const js = await request.get(script!, { headers: IDENTITY.viewer });
  expect(js.status()).toBe(200);
  expect(js.headers()['content-type']).toMatch(/javascript/);
  expect(html).not.toMatch(/https?:\/\//); // nothing loaded from outside the hub

  const me = await request.get('/api/v1/me', { headers: IDENTITY.viewer });
  expect(await me.json()).toMatchObject({ user: 'kim', role: 'viewer', timezone: 'Australia/Brisbane', blink: 'not_configured' });
  const missing = await request.get('/api/v1/no-such-route', { headers: IDENTITY.viewer });
  expect(missing.status()).toBe(404);
  expect((await missing.json()).error).toBeTruthy();
  // Without the proxy's identity there is nothing, not even the page.
  expect((await request.get('/')).status()).toBe(401);
});

test('viewer: the dashboard shows each camera with its latest still', async ({ browser }) => {
  const page = await openAs(browser, 'viewer', '/');
  await expect(page.getByTestId(/^tile-/)).toHaveCount(4);
  await liveOpen(page);
  await expect
    .poll(() => page.evaluate(() => [...document.querySelectorAll<HTMLImageElement>('.tile img')].every((i) => i.complete && i.naturalWidth > 0)))
    .toBe(true);
  const src = await page.locator('.tile img').first().evaluate((i: HTMLImageElement) => i.currentSrc);
  expect(src).toMatch(/\/api\/v1\/cameras\/[^/]+\/still\?w=\d+&h=\d+&fit=cover&fmt=webp&v=/);
  await expect(page.getByTestId('role')).toHaveText('viewer');
  await expect(page.getByRole('navigation', { name: 'Main' }).getByRole('link', { name: /Settings/ })).toHaveCount(0);

  const front = page.getByTestId('tile-front');
  // Asking Blink for a snapshot is for family and admin (kents_plan_v02 2.2; roles.spec.ts): a viewer is not offered it.
  await expect(front.getByRole('button', { name: 'Live', exact: true })).toBeVisible();
  await expect(front.getByRole('button', { name: 'Refresh snapshot' })).toHaveCount(0);
  await expect(page.getByRole('alert')).toHaveCount(0);
  await page.screenshot({ path: shot('01-dashboard-viewer'), fullPage: true });

  const phone = await openAs(browser, 'viewer', '/', PHONE);
  await expect(phone.getByTestId(/^tile-/)).toHaveCount(4);
  await expect.poll(() => phone.evaluate(() => document.documentElement.scrollWidth <= window.innerWidth)).toBe(true); // no sideways scrolling
  await phone.screenshot({ path: shot('02-dashboard-phone'), fullPage: true });
});

test('viewer: events in hub time; a clip plays, with stills, download and "reviewed"', async ({ browser }) => {
  const s = state();
  const page = await openAs(browser, 'viewer', '/events');
  await expect(page.getByTestId('event-row')).toHaveCount(10);
  expect(await page.evaluate(() => Intl.DateTimeFormat().resolvedOptions().timeZone)).toBe('America/New_York');

  // Three clips were recorded at 14:30:00 UTC: 00:30 the next day in Brisbane (09:30 in New York).
  const at1430 = s.manifest.clips.filter((c) => c.expect === 'upload' && c.utc?.endsWith('T14:30:00Z'));
  expect(at1430).toHaveLength(3);
  const hm = brisbaneHm(at1430[0]!.utc!);
  expect(hm).toBe('00:30');
  await expect(page.getByTestId('event-time').filter({ hasText: hm })).toHaveCount(3);
  await expect(page.getByTestId('event-time').filter({ hasText: '09:30' })).toHaveCount(0);
  await page.screenshot({ path: shot('03-events-viewer'), fullPage: true });

  const ranges: number[] = [];
  page.on('response', (r) => {
    if (r.url().includes('/clip')) ranges.push(r.status());
  });
  await page.getByTestId('event-row').filter({ hasText: 'Front' }).filter({ hasText: hm }).first().click();
  await expect(page.getByTestId('event-when')).toContainText(':30:00');
  const video = page.getByTestId('clip');
  await expect(video).toBeVisible();
  const canPlay = await video.evaluate((v: HTMLVideoElement) => v.canPlayType('video/mp4; codecs="avc1.42E01E, mp4a.40.2"'));
  expect(canPlay, 'this browser cannot play H.264; run with E2E_CHANNEL=msedge or chrome').not.toBe('');
  await video.evaluate((v: HTMLVideoElement) => {
    v.muted = true;
    return v.play();
  });
  await expect.poll(() => video.evaluate((v: HTMLVideoElement) => v.currentTime)).toBeGreaterThan(0.5);
  expect(await video.evaluate((v: HTMLVideoElement) => v.readyState)).toBeGreaterThanOrEqual(2);
  expect(ranges).toContain(206); // played through HTTP Range
  await expect(page.locator('.stills img')).not.toHaveCount(0);

  const [download] = await Promise.all([page.waitForEvent('download'), page.getByRole('link', { name: 'Download clip' }).click()]);
  expect(download.suggestedFilename()).toMatch(/^front_\d{4}-\d{2}-\d{2}_00-30-00(_\d+)?\.mp4$/);
  const file = readFileSync(await download.path());
  expect(file.length).toBeGreaterThan(64 * 1024);
  expect(file.subarray(4, 8).toString('latin1')).toBe('ftyp'); // an MP4, not an error page

  await expect(page.getByTestId('pin')).toHaveCount(0);
  await expect(page.getByTestId('delete')).toHaveCount(0);
  // Opening the event reviewed it; "Mark as new" undoes that, "Mark reviewed" redoes it.
  await expect(page.getByTestId('review')).toHaveText('Mark as new');
  await expect(page.getByText('Yes, by kim')).toBeVisible();
  await page.getByTestId('review').click();
  await expect(page.getByTestId('review')).toHaveText('Mark reviewed');
  await expect(page.getByText('Not yet')).toBeVisible();
  await page.getByTestId('review').click();
  await expect(page.getByTestId('review')).toHaveText('Mark as new');
  await expect(page.getByText('Yes, by kim')).toBeVisible();
  await video.evaluate((v: HTMLVideoElement) => v.pause());
  await page.screenshot({ path: shot('04-event-viewer'), fullPage: true });

  // The list shows it reviewed when we go back.
  await page.getByRole('link', { name: '← Events' }).click();
  await expect(page.getByTestId('event-row').filter({ hasText: 'Reviewed' }).filter({ hasNotText: 'Not reviewed' })).toHaveCount(1);

  const phone = await openAs(browser, 'viewer', '/events', PHONE);
  await expect(phone.getByTestId('event-row')).toHaveCount(10);
  await expect.poll(() => phone.evaluate(() => document.documentElement.scrollWidth <= window.innerWidth)).toBe(true);
  await phone.screenshot({ path: shot('05-events-phone'), fullPage: false });
});

test('live: a new clip shows up on an open events page and dashboard without a reload', async ({ browser }) => {
  const s = state();
  const events = await openAs(browser, 'viewer', '/events');
  const dash = await openAs(browser, 'admin', '/');
  await expect(events.getByTestId('event-row')).toHaveCount(10);
  await liveOpen(events);
  await liveOpen(dash);
  const frontCount = await dash.getByTestId('tile-front').locator('.tile-count').textContent();
  await events.evaluate(() => {
    (window as unknown as { __noReload: string }).__noReload = 'still the same page';
  });

  const clip = addClipToCard(s.cardDir, 'Front');
  const summary = runSimulator(s);
  expect(JSON.stringify(summary)).toContain(clip.path);

  await expect(events.getByTestId('event-row')).toHaveCount(11, { timeout: 30_000 });
  const first = events.getByTestId('event-row').first();
  await expect(first).toContainText('Front');
  await expect(first).toContainText('new');
  await expect(first.getByTestId('event-time')).toContainText(brisbaneHm(clip.utc.toISOString()));
  // Its thumbnail follows when the hub has made the stills (event_updated "stills").
  await expect(first.locator('img')).toHaveCount(1, { timeout: 30_000 });
  expect(await events.evaluate(() => (window as unknown as { __noReload?: string }).__noReload)).toBe('still the same page');
  await events.screenshot({ path: shot('06-live-new-event'), fullPage: false });

  // The dashboard counted it too.
  await expect(dash.getByTestId('tile-front').locator('.tile-count')).not.toHaveText(frontCount ?? '', { timeout: 30_000 });
});

test('admin: a configuration change round trip, a conflicting save (412) and the history', async ({ browser, request }) => {
  const admin = { headers: IDENTITY.admin };
  const page = await openAs(browser, 'admin', '/settings/config');
  await liveOpen(page);
  const days = page.locator('#cfg-system-retention-detection_days');
  await page.getByText('Keeping clips on the share').click();
  await expect(days).toHaveValue('10');
  await days.fill('12');
  await expect(page.getByText('1 unsaved change')).toBeVisible();
  await page.getByTestId('save-config').click();
  await expect(page.getByText(/^Saved\. The configuration is now version \d+\.$/)).toBeVisible();
  let cfg = await (await request.get('/api/v1/config', admin)).json();
  expect(cfg.config.system.retention.detection_days).toBe(12);

  await page.reload();
  await page.getByText('Keeping clips on the share').click();
  await expect(days).toHaveValue('12');

  // I start a change; someone else saves another one first.
  await days.fill('13');
  cfg = await (await request.get('/api/v1/config', admin)).json();
  const other = await request.patch('/api/v1/config', {
    headers: { ...IDENTITY.admin, 'If-Match': `"${cfg.etag}"` },
    data: { system: { retention: { alert_days: 31 } } },
  });
  expect(other.status()).toBe(200);
  await expect(page.getByText('Someone else saved a newer version.')).toBeVisible(); // told live
  await page.getByTestId('save-config').click(); // save anyway: the hub answers 412
  await expect(page.getByText('Someone else saved first.')).toBeVisible();
  await expect(page.locator('#cfg-system-retention-alert_days')).toHaveValue('31');
  await expect(days).toHaveValue('12');
  await page.screenshot({ path: shot('07-config-412'), fullPage: false });
  await page.getByRole('button', { name: 'Put my changes back' }).click();
  await expect(days).toHaveValue('13');
  await page.getByTestId('save-config').click();
  await expect(page.getByText(/^Saved\. The configuration is now version \d+\.$/)).toBeVisible();
  cfg = await (await request.get('/api/v1/config', admin)).json();
  expect(cfg.config.system.retention).toMatchObject({ detection_days: 13, alert_days: 31 });

  // A value the hub refuses never leaves the page.
  await days.fill('0');
  await expect(page.getByText('At least 1.')).toBeVisible();
  await expect(page.getByTestId('save-config')).toBeDisabled();
  await page.getByRole('button', { name: 'Discard' }).click();

  await page.getByRole('link', { name: 'History' }).click();
  const versions = page.locator('.history-row');
  await expect(versions.first()).toContainText('current');
  const older = versions.nth(2);
  await older.getByRole('button', { name: 'Show changes' }).click();
  await expect(older.getByText('Going back would change:')).toBeVisible();
  await expect(older.locator('.changes')).toContainText('system.retention');
  await page.screenshot({ path: shot('08-config-history'), fullPage: true });
});

test('admin: add a display; its key is shown once and works on the device listener', async ({ browser, request }) => {
  const s = state();
  const page = await openAs(browser, 'admin', '/settings/displays');
  await page.getByLabel('Id').fill('display-e2e');
  await page.getByLabel('Name (optional)').fill('E2E display');
  await page.getByRole('button', { name: 'Add display' }).click();
  const dialog = page.getByRole('dialog');
  await expect(dialog).toContainText('It is shown only now.');
  const key = (await page.getByTestId('device-key-value').textContent())!.trim();
  expect(key.length).toBeGreaterThanOrEqual(20);
  await page.screenshot({ path: shot('09-display-key'), fullPage: false });

  const device = (k: string) =>
    request.get(`http://127.0.0.1:${s.devicePort}/api/v1/device/config`, { headers: { 'X-Device-Id': 'display-e2e', 'X-Api-Key': k } });
  const ok = await device(key);
  expect(ok.status()).toBe(200);
  expect((await ok.json()).device.name).toBe('E2E display');

  await dialog.getByRole('button', { name: 'I have noted the key' }).click();
  await expect(page.getByRole('dialog')).toHaveCount(0);
  expect(await page.content()).not.toContain(key); // shown once
  const card = page.getByTestId('device-display-e2e');
  await expect(card).toContainText('Offline');

  // A command to a display that is not connected: a plain answer.
  await card.getByRole('button', { name: 'Send' }).click();
  await expect(card.getByText('The display is not connected, so it cannot take commands now.')).toBeVisible();

  // New key: the old one stops working at once.
  await card.getByRole('button', { name: 'New key' }).click();
  await page.getByRole('dialog').getByRole('button', { name: 'Make a new key' }).click();
  const key2 = (await page.getByTestId('device-key-value').textContent())!.trim();
  expect(key2).not.toBe(key);
  expect((await device(key)).status()).toBe(401);
  expect((await device(key2)).status()).toBe(200);
  await page.getByRole('button', { name: 'I have noted the key' }).click();

  await card.getByRole('button', { name: 'Remove' }).click();
  await page.getByRole('dialog').getByRole('button', { name: 'Remove' }).click();
  await expect(page.getByTestId('device-display-e2e')).toHaveCount(0);
  expect((await device(key2)).status()).toBe(401);
});

test('admin: rename a camera and pick its display tile; the display sees both', async ({ browser, request }) => {
  const s = state();
  const asDisplay = (path: string) =>
    request.get(`http://127.0.0.1:${s.devicePort}/api/v1${path}`, { headers: { 'X-Device-Id': s.deviceId, 'X-Api-Key': s.deviceKey } });
  const camsNow = async () => (await (await asDisplay('/cameras')).json()).cameras as { id: string; name: string }[];
  const before = await camsNow();
  const at = before.findIndex((c) => c.id === 'front');
  const oldName = before[at]!.name;
  const [there, back] = at < before.length - 1 ? ['down', 'up'] : ['up', 'down'];

  const page = await openAs(browser, 'admin', '/settings');
  await liveOpen(page);
  const row = page.getByTestId('camrow-front');
  await expect(row).toBeVisible();
  await expect(page.getByTestId(/^camrow-/)).toHaveCount(4);
  await row.getByLabel('Name', { exact: true }).fill('Driveway');
  await row.getByRole('button', { name: `Move Driveway ${there}` }).click();
  await page.screenshot({ path: shot('12-cameras-settings'), fullPage: true });
  await page.getByTestId('save-cameras').click();
  await expect(page.getByText('Saved. The display shows the change within a few seconds.')).toBeVisible();

  // The display's own camera list: the new name, in the new place.
  const cams = await camsNow();
  expect(cams.find((c) => c.id === 'front')?.name).toBe('Driveway');
  expect(cams.findIndex((c) => c.id === 'front')).toBe(there === 'down' ? at + 1 : at - 1);
  // The dashboard follows without a reload.
  const dash = await openAs(browser, 'viewer', '/');
  await expect(dash.getByTestId('tile-front').getByRole('heading')).toHaveText('Driveway');

  // Take it off the display: the display's configuration lists the other three.
  await page.getByTestId('camrow-front').getByLabel(/Tile on /).uncheck();
  await page.getByTestId('save-cameras').click();
  await expect(page.getByText('Saved. The display shows the change within a few seconds.')).toBeVisible();
  const cfg = await (await asDisplay('/device/config')).json();
  expect(cfg.device.summary_cameras).toHaveLength(3);
  expect(cfg.device.summary_cameras).not.toContain('front');

  // Put everything back for the tests after this one.
  await page.getByTestId('camrow-front').getByLabel(/Tile on /).check();
  await page.getByTestId('camrow-front').getByLabel('Name', { exact: true }).fill(oldName);
  await page.getByTestId('camrow-front').getByRole('button', { name: `Move ${oldName} ${back}` }).click();
  await page.getByTestId('save-cameras').click();
  await expect(page.getByText('Saved. The display shows the change within a few seconds.')).toBeVisible();
  expect((await (await asDisplay('/device/config')).json()).device.summary_cameras).toEqual([]);
  expect((await camsNow()).map((c) => c.id)).toEqual(before.map((c) => c.id));
});

test('admin: system page, Blink not set up, clean-up and secrets', async ({ browser }) => {
  const page = await openAs(browser, 'admin', '/system');
  const blink = page.locator('#blink');
  await expect(blink).toContainText('Not set up');
  await expect(blink).toContainText('This hub has no Blink client yet.');
  await blink.getByRole('button', { name: 'Start sign-in' }).click();
  await expect(blink.getByText('Sign-in is not possible yet: this hub has no Blink client installed.')).toBeVisible();
  // The address goes to the hub only; this hub has no Blink client and contacts nobody.
  await blink.getByPlaceholder('Address after sign-in').fill('https://example.invalid/after-sign-in?code=not-real');
  await blink.getByRole('button', { name: 'Finish sign-in' }).click();
  await expect(blink.getByText('The hub cannot finish a sign-in: it has no Blink client installed yet.')).toBeVisible();
  await expect(page.getByTestId('device-display-1')).toContainText('display-1');
  await expect(page.getByTestId('hub-log')).toContainText('Display display-1');

  await page.getByRole('button', { name: 'Run clean-up now' }).click();
  await page.getByRole('dialog').getByRole('button', { name: 'Run clean-up' }).click();
  await expect(page.getByText(/Nothing was old enough to remove\.|Removed \d+/).first()).toBeVisible();
  await page.screenshot({ path: shot('10-system-admin'), fullPage: true });

  await page.goto('/settings/secrets');
  const value = 'apprise-value-e2e-never-shown';
  await page.getByLabel('Name').fill('apprise_e2e');
  await page.getByLabel('Value').fill(value);
  await page.getByRole('button', { name: 'Store' }).click();
  await expect(page.getByText('Stored “apprise_e2e”. Its value cannot be read back.')).toBeVisible();
  await expect(page.getByTestId('secret-list')).toContainText('apprise_e2e');
  expect(await page.content()).not.toContain(value);
  await page.getByTestId('secret-list').getByRole('button', { name: 'Delete' }).click();
  await page.getByRole('dialog').getByRole('button', { name: 'Delete' }).click();
  await expect(page.getByText('No secrets stored.')).toBeVisible();
});

test('viewer: no admin controls on settings or system, and the hub agrees', async ({ browser, request }) => {
  const page = await openAs(browser, 'viewer', '/settings');
  await expect(page.getByText('Settings are for admins.')).toBeVisible();
  await page.goto('/system');
  await expect(page.locator('#blink')).toContainText('Not set up');
  await expect(page.getByTestId('blink-signin')).toHaveCount(0);
  await expect(page.getByRole('button', { name: 'Run clean-up now' })).toHaveCount(0);
  await page.screenshot({ path: shot('11-system-viewer'), fullPage: true });
  expect((await request.get('/api/v1/config', { headers: IDENTITY.viewer })).status()).toBe(403);
  expect((await request.post('/api/v1/retention/sweep', { headers: IDENTITY.viewer })).status()).toBe(403);
});
