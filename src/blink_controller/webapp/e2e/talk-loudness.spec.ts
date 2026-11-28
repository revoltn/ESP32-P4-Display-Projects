// Talk loudness (2026-11-28: the doorbell heard the browser, "very quiet") in a real browser against the real
// hub: the per-camera row on Settings > Cameras, and the admin's Loudness slider in the live view's talk
// control with "Save for this camera". The hub here has no Blink, so the test plays the hub's part where
// Blink would be: it answers POST /live itself and speaks on the talk socket (routeWebSocket), as talk.py
// does to an admin. The microphone is Chromium's fake device. Saving goes through the hub's real config.
// Screenshots 37 to 39.

import { expect, test, type APIRequestContext, type Page, type WebSocketRoute } from '@playwright/test';
import { IDENTITY, pageErrors, proxyUrl, shot } from './hub';

test.describe.configure({ mode: 'serial' });
test.use({ launchOptions: { args: ['--use-fake-ui-for-media-stream', '--use-fake-device-for-media-stream'] } });

test.afterEach(() => {
  expect(pageErrors, 'script errors in the page').toEqual([]);
});

const admin = { headers: IDENTITY.admin };
const SID = 'lv_e2e_talk';

async function config(request: APIRequestContext) {
  const res = await request.get('/api/v1/config', admin);
  return { etag: res.headers().etag!, cfg: (await res.json()).config as { system: { cameras: Record<string, unknown>[]; live: Record<string, unknown> } } };
}

async function front(request: APIRequestContext): Promise<Record<string, unknown>> {
  const { cfg } = await config(request);
  const cam = cfg.system.cameras.find((c) => c.name === 'Front');
  expect(cam, 'the fake card has a camera called Front').toBeTruthy();
  return cam!;
}

async function setFrontGain(request: APIRequestContext, db: number | null) {
  const { etag, cfg } = await config(request);
  const cams = cfg.system.cameras.map((c) => (c.name === 'Front' ? { ...c, talk_gain_db: db } : c));
  const res = await request.patch('/api/v1/config', { headers: { ...IDENTITY.admin, 'If-Match': etag }, data: { system: { cameras: cams } } });
  expect(res.status()).toBe(200);
}

test('Settings > Cameras: a camera gets its own talk loudness beside its highlights', async ({ browser, request }) => {
  await setFrontGain(request, null);
  const cam = await front(request);
  const ctx = await browser.newContext({ baseURL: proxyUrl('admin'), viewport: { width: 1280, height: 900 } });
  const page = await ctx.newPage();
  page.on('pageerror', (err) => pageErrors.push(`/settings: ${err.message}`));
  await page.goto('/settings');
  const row = page.getByTestId(`talk-gain-${cam.id}`);
  await expect(row).toBeVisible();
  const same = row.getByRole('checkbox', { name: 'Front: talk loudness as all cameras' });
  const slider = row.getByRole('slider', { name: 'Front: talk loudness in dB' });
  await expect(same).toBeChecked();
  await expect(row).toContainText('As all cameras (+12 dB)');
  await expect(slider).toBeDisabled();

  await same.uncheck();
  await slider.fill('18');
  await expect(row).toContainText('+18 dB');
  await page.locator('.savebar summary').click();
  await expect(page.locator('.savebar')).toContainText('Front: talk loudness +18 dB');
  await page.getByTestId(`camrow-${cam.id}`).scrollIntoViewIfNeeded();
  await page.screenshot({ path: shot('37-cameras-talk-loudness') });
  await page.getByTestId('save-cameras').click();
  await expect(page.getByText('Saved. The display shows the change within a few seconds.')).toBeVisible();
  expect((await front(request)).talk_gain_db).toBe(18);

  // Back to the value for all cameras.
  await same.check();
  await page.getByTestId('save-cameras').click();
  await expect(page.getByText('Saved. The display shows the change within a few seconds.')).toBeVisible();
  expect((await front(request)).talk_gain_db).toBeNull();
  await ctx.close();
});

/** An admin's Dashboard with the live view and its talk socket played by the test. */
async function openLiveAsAdmin(browser: import('@playwright/test').Browser): Promise<{ page: Page; talk: () => WebSocketRoute; said: string[] }> {
  const ctx = await browser.newContext({ baseURL: proxyUrl('admin'), viewport: { width: 1280, height: 900 }, permissions: ['microphone'] });
  const page = await ctx.newPage();
  page.on('pageerror', (err) => pageErrors.push(`/: ${err.message}`));
  page.on('console', (msg) => {
    if (msg.type() === 'error' && !/Failed to load resource/.test(msg.text())) pageErrors.push(`/: console: ${msg.text()}`);
  });
  let hubSocket: WebSocketRoute | null = null;
  await page.routeWebSocket(/\/api\/v1\/ws$/, (ws) => {
    const server = ws.connectToServer();
    server.onMessage((m) => ws.send(m));
    ws.onMessage((m) => server.send(m));
    hubSocket = ws;
  });
  await page.routeWebSocket(/\/api\/v1\/live\/[^/]+\/ts$/, () => undefined);
  let talk: WebSocketRoute | null = null;
  const said: string[] = [];
  await page.routeWebSocket(/\/api\/v1\/live\/[^/]+\/talk$/, (ws) => {
    talk = ws;
    ws.onMessage((m) => {
      if (typeof m === 'string') said.push(m); // the page's text; PCM frames are binary
    });
  });
  await page.route(/\/api\/v1\/live(\/[^/?]+)?$/, async (r) => {
    const req = r.request();
    if (req.method() === 'POST') {
      const camera = (JSON.parse(req.postData() ?? '{}') as { camera?: string }).camera ?? 'front';
      await r.fulfill({
        status: 201,
        contentType: 'application/json',
        body: JSON.stringify({
          sid: SID, camera, camera_name: 'Front', state: 'starting', reason: '', detail: '', remaining_s: null, cap_s: 300,
          ts_ws: `/api/v1/live/${SID}/ts`, talk: true, talk_ws: `/api/v1/live/${SID}/talk`,
        }),
      });
    } else if (req.method() === 'DELETE') {
      await r.fulfill({ status: 204 });
    } else {
      await r.continue();
    }
  });
  await page.goto('/');
  await expect(page.getByTestId('live-status').first()).toHaveAttribute('data-status', 'open');
  await page.getByRole('button', { name: 'Watch Front live' }).click();
  const dialog = page.getByRole('dialog', { name: 'Live view: Front' });
  await expect(dialog).toBeVisible();
  hubSocket!.send(JSON.stringify({ t: 'live', sid: SID, camera: 'front', state: 'streaming', reason: '', detail: null, remaining_s: 290 }));
  return { page, talk: () => talk!, said };
}

const VARIANTS = [
  { name: 'pts90k', summary: 'Teethree89/BlinkBridge: PNS off, 40k, 90 kHz timestamps from 0, ADTS (heard at the doorbell)' },
  { name: 'pr1303', summary: 'blinkpy PR #1303 (the first, silent, try)' },
];

test('live view: an admin tries a loudness for the next unmute, then saves it for the camera', async ({ browser, request }) => {
  await setFrontGain(request, null);
  const cam = await front(request);
  const { page, talk, said } = await openLiveAsAdmin(browser);
  const dialog = page.getByRole('dialog', { name: 'Live view: Front' });
  await dialog.getByRole('button', { name: '🎙 Use microphone' }).click();
  await expect.poll(() => (talk() ? 1 : 0)).toBe(1);
  // What talk.py says to an admin when the socket opens.
  talk().send(JSON.stringify({ t: 'talk', state: 'muted', variant: 'pts90k', variants: VARIANTS, gain: 12, gain_from: 'system', gain_max: 24 }));
  const slider = dialog.getByRole('slider', { name: 'Loudness' });
  await expect(slider).toHaveValue('12');
  await expect(dialog.getByTestId('talk-gain-note')).toHaveText('Default +12 dB, from the setting for all cameras. A change applies from the next unmute.');

  await slider.fill('15');
  await expect(dialog.getByTestId('talk-gain-note')).toContainText('Tried at the next unmute, not saved.');
  await dialog.getByRole('button', { name: '🎙 Unmute mic' }).click();
  await expect.poll(() => said.map((s) => JSON.parse(s))).toEqual([{ t: 'mic', on: true, variant: 'pts90k', gain: 15 }]);
  talk().send(JSON.stringify({ t: 'talk', state: 'live', camera_answered: true, variant: 'pts90k', gain: 15, gain_from: 'unmute' }));
  await expect(dialog.locator('.talk-live')).toHaveText('● Mic live · pts90k · +15 dB');
  await slider.fill('18');
  await expect(dialog.getByTestId('talk-gain-note')).toContainText('Takes effect at the next unmute (now +15 dB).');
  await dialog.locator('.talk-control').scrollIntoViewIfNeeded();
  await page.screenshot({ path: shot('38-talk-loudness-slider-live') });

  await dialog.getByRole('button', { name: '🎙 Mute mic' }).click();
  talk().send(JSON.stringify({ t: 'talk', state: 'muted', gain: 12, gain_from: 'system' }));
  await dialog.getByRole('button', { name: 'Save for this camera' }).click();
  await expect(dialog.getByText('Saved: +18 dB for this camera, from the next unmute.')).toBeVisible();
  await expect(dialog.getByTestId('talk-gain-note')).toContainText("Default +18 dB, from this camera's setting.");
  await expect(dialog.getByRole('button', { name: 'Save for this camera' })).toBeDisabled();
  expect((await front(request)).talk_gain_db).toBe(18);
  expect(cam.id).toBeTruthy();
  await page.screenshot({ path: shot('39-talk-loudness-saved-for-camera') });

  // The next unmute carries no gain: the hub takes the camera's own 18.
  await dialog.getByRole('button', { name: '🎙 Unmute mic' }).click();
  await expect.poll(() => said.length).toBe(3);
  expect(JSON.parse(said[2]!)).toEqual({ t: 'mic', on: true, variant: 'pts90k' });
  await page.context().close();
});

test('a viewer sees no loudness control', async ({ browser }) => {
  const ctx = await browser.newContext({ baseURL: proxyUrl('viewer'), viewport: { width: 1280, height: 900 }, permissions: ['microphone'] });
  const page = await ctx.newPage();
  page.on('pageerror', (err) => pageErrors.push(`/ (viewer): ${err.message}`));
  let talk: WebSocketRoute | null = null;
  await page.routeWebSocket(/\/api\/v1\/live\/[^/]+\/ts$/, () => undefined);
  await page.routeWebSocket(/\/api\/v1\/live\/[^/]+\/talk$/, (ws) => {
    talk = ws;
  });
  await page.route(/\/api\/v1\/live$/, (r) =>
    r.fulfill({
      status: 201,
      contentType: 'application/json',
      body: JSON.stringify({ sid: SID, camera: 'front', camera_name: 'Front', state: 'starting', reason: '', detail: '', remaining_s: null, cap_s: 300, ts_ws: `/api/v1/live/${SID}/ts`, talk: true, talk_ws: `/api/v1/live/${SID}/talk` }),
    }),
  );
  await page.goto('/');
  await page.getByRole('button', { name: 'Watch Front live' }).click();
  const dialog = page.getByRole('dialog', { name: 'Live view: Front' });
  await dialog.getByRole('button', { name: '🎙 Use microphone' }).click();
  await expect.poll(() => (talk ? 1 : 0)).toBe(1);
  talk!.send(JSON.stringify({ t: 'talk', state: 'muted' })); // what talk.py says to a viewer
  await expect(dialog.getByRole('button', { name: '🎙 Unmute mic' })).toBeVisible();
  await expect(dialog.getByRole('slider')).toHaveCount(0);
  await expect(dialog.getByRole('button', { name: 'Save for this camera' })).toHaveCount(0);
  await ctx.close();
});

test('put the configuration back', async ({ request }) => {
  await setFrontGain(request, null);
});
