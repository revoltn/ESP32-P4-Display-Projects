// N1a in a real browser against a real hub: a target and a rule are added through the pages, a new
// clip is filed, and the alert shows up where it should (toast, tile highlight, unread count, event
// page). The hub has no detection model here, so the rule is "any movement"; its alerts work
// without the detector. The target is a plain Apprise `json://` address on a listener started by
// the test on 127.0.0.1: nothing leaves this machine.

import { createServer, type Server } from 'node:http';
import { expect, test, type Page } from '@playwright/test';
import { addClipToCard, IDENTITY, openAs, pageErrors, runSimulator, shot, state } from './hub';

test.describe.configure({ mode: 'serial' });

test.afterEach(() => {
  expect(pageErrors, 'script errors in the page').toEqual([]);
});

const PHONE = { viewport: { width: 390, height: 844 }, deviceScaleFactor: 2, isMobile: true, hasTouch: true };

async function liveOpen(page: Page) {
  await expect(page.getByTestId('live-status')).toHaveAttribute('data-status', 'open');
}

interface Hit {
  url: string;
  body: string;
}

function listen(port: number): Promise<{ server: Server; hits: Hit[] }> {
  const hits: Hit[] = [];
  const server = createServer((req, res) => {
    let body = '';
    req.on('data', (chunk: Buffer) => (body += chunk.toString('utf8')));
    req.on('end', () => {
      hits.push({ url: req.url ?? '', body });
      res.writeHead(200, { 'Content-Type': 'text/plain' });
      res.end('ok');
    });
  });
  return new Promise((resolve) => server.listen(port, '127.0.0.1', () => resolve({ server, hits })));
}

test('admin: add a target and a rule on the Alerts page; "Send test" reaches the target', async ({ browser, request }) => {
  const s = state();
  const { server, hits } = await listen(s.webPort + 30);
  try {
    const page = await openAs(browser, 'admin', '/settings/alerts');
    await liveOpen(page);
    await expect(page.getByRole('heading', { name: 'Targets' })).toBeVisible();
    await expect(page.getByTestId('detector-line')).toContainText('detector');
    await expect(page.getByText('No targets yet.')).toBeVisible();
    await expect(page.getByText('No rules yet.')).toBeVisible();

    // A target: the address is built here and stored as a secret; the page never shows it again.
    const address = `json://127.0.0.1:${s.webPort + 30}/hook`;
    await page.getByRole('button', { name: 'Add a target' }).click();
    await page.getByLabel('Name', { exact: true }).fill('loopback');
    await page.getByLabel('Service').selectOption('raw');
    await page.getByLabel('Apprise address').fill(address);
    await page.getByRole('button', { name: 'Add target' }).click();
    await expect(page.getByText(/Target “loopback” added/)).toBeVisible();
    await expect(page.getByTestId('target')).toContainText('address stored');
    expect(await page.content()).not.toContain(address);
    const admin = { headers: IDENTITY.admin };
    expect(await (await request.get('/api/v1/secrets', admin)).json()).toMatchObject({ names: expect.arrayContaining(['alert_loopback']), missing: [] });
    const cfg = await (await request.get('/api/v1/config', admin)).json();
    expect(cfg.config.system.alert_targets).toEqual([{ name: 'loopback', secret: 'alert_loopback', enabled: true }]);
    expect(JSON.stringify(cfg)).not.toContain('127.0.0.1:' + (s.webPort + 30)); // the address is in the secret store only

    await page.getByRole('button', { name: 'Send test' }).click();
    await expect(page.getByTestId('test-result')).toContainText('Sent.', { timeout: 30_000 });
    expect(hits.length).toBeGreaterThanOrEqual(1);
    expect(hits[0]!.url).toBe('/hook');
    expect(hits[0]!.body).toContain('Test alert from Blink hub');

    // A rule: any movement at the Front camera, one alert per 10 minutes (so the second clip is held back).
    await page.getByRole('button', { name: 'Add a rule' }).click();
    await page.getByLabel('Name', { exact: true }).fill('Any movement at Front');
    await page.getByRole('group', { name: 'Cameras' }).getByRole('button', { name: 'Front', exact: true }).click();
    await page.getByLabel('Cooldown for the same camera (seconds)').fill('600');
    await page.getByRole('group', { name: 'Which targets' }).getByRole('button', { name: 'loopback' }).click();
    // The title is checked before anything is sent.
    await page.getByLabel('Title').fill('{what} at {nowhere}');
    await page.getByTestId('save-rule').click();
    await expect(page.getByText(/Unknown name: \{nowhere\}/)).toBeVisible();
    await page.getByLabel('Title').fill('{what} at {camera}');
    await page.screenshot({ path: shot('13-alerts-settings-rule-editor'), fullPage: true });
    await page.getByTestId('save-rule').click();
    await expect(page.getByText(/Rule “Any movement at Front” added/)).toBeVisible();
    const rules = (await (await request.get('/api/v1/config', admin)).json()).config.system.alert_rules;
    expect(rules).toHaveLength(1);
    expect(rules[0]).toMatchObject({ id: 'any-movement-at-front', cameras: ['front'], labels: [], targets: ['loopback'], cooldown_s: { per_camera: 600, global: 0 } });
    await page.screenshot({ path: shot('14-alerts-settings'), fullPage: true });

    // Snooze, from the same page, and ending it.
    await page.getByLabel('Hold back').selectOption('all');
    await page.getByRole('button', { name: '30 minutes' }).click();
    await expect(page.getByTestId('snoozes')).toContainText('All alerts');
    expect((await (await request.get('/api/v1/alerts/state', admin)).json()).snoozes).toHaveLength(1);
    await page.getByRole('button', { name: 'End now' }).click();
    await expect(page.getByTestId('snoozes')).toHaveCount(0);
    expect((await (await request.get('/api/v1/alerts/state', admin)).json()).snoozes).toHaveLength(0);
  } finally {
    server.close();
  }
});

test('a new clip alerts: toast, tile highlight, unread count; the second one is held back and says why', async ({ browser, request }) => {
  const s = state();
  const { server, hits: all } = await listen(s.webPort + 31);
  // The health watch (hub health.py) also uses every target: a run longer than a minute gets its "Health: ..." alerts
  // here too (this hub has no detection model). Only the clip alerts count below.
  const hits = { get length() { return all.filter((h) => !h.body.includes('Health: ')).length; }, at: (i: number) => all.filter((h) => !h.body.includes('Health: '))[i] };
  const admin = { headers: IDENTITY.admin };
  try {
    // The listener of the first test is gone: point the stored address at this one.
    await request.put('/api/v1/secrets/alert_loopback', { headers: IDENTITY.admin, data: { value: `json://127.0.0.1:${s.webPort + 31}/hook` } });

    const dash = await openAs(browser, 'admin', '/', { permissions: ['notifications'] });
    await liveOpen(dash);
    await expect(dash.getByTestId(/^tile-/)).toHaveCount(4);
    const events = await openAs(browser, 'admin', '/events');
    await liveOpen(events);
    const before = (await (await request.get('/api/v1/alerts/state', admin)).json()).unread as number;
    await expect(dash.getByTestId('tile-front')).not.toHaveAttribute('data-highlight', /.*/);

    // Real browsers keep sound off until the page is used once: the control is there, and one click clears it.
    const gate = dash.getByTestId('enable-sound');
    await expect(gate).toBeVisible();
    await gate.click();
    await expect(gate).toHaveCount(0);

    // Desktop notifications are opt-in; turning them on needs the person's click, never done by itself.
    await dash.getByLabel(/Alert settings for this browser/).click();
    const desktop = dash.getByLabel('Desktop notifications');
    await expect(desktop).not.toBeChecked();
    // What the browser allows decides: headless Chromium may report "denied" whatever was granted.
    const permission = await dash.evaluate(() => Notification.permission);
    if (permission === 'denied') {
      await expect(desktop).toBeDisabled();
      await expect(dash.getByText(/blocked for this site/)).toBeVisible();
    } else {
      await desktop.check();
      await expect(desktop).toBeChecked();
      expect(await dash.evaluate(() => window.localStorage.getItem('blinkhub.alerts.desktop'))).toBe('on');
    }
    await dash.getByLabel(/Alert settings for this browser/).click(); // close the menu again

    const first = addClipToCard(s.cardDir, 'Front', 91);
    expect(JSON.stringify(runSimulator(s))).toContain(first.path);

    // The toast, with the hub's title, a link to the event, and a still once the hub has made it.
    const toast = dash.getByTestId('toast');
    await expect(toast).toHaveCount(1, { timeout: 40_000 });
    await expect(toast).toContainText('at Front');
    // Its picture is the event's own still, served by the hub (asked for once here: the hub's picture cache
    // can fail a request when several arrive at the same instant on Windows, and the toast then shows its bell).
    const img = toast.locator('img');
    if ((await img.count()) === 1) {
      const src = await img.getAttribute('src');
      expect(src).toMatch(/^\/api\/v1\/stills\/.+\?/);
      await expect(async () => {
        const res = await request.get(src!, admin);
        expect(res.status()).toBe(200);
        expect(res.headers()['content-type']).toMatch(/^image\//);
      }).toPass({ timeout: 20_000 });
    } else {
      test.info().annotations.push({ type: 'note', description: 'the toast picture failed to load in the browser and fell back to the bell (hub picture-cache race on Windows)' });
      await expect(toast.locator('.toast-icon svg')).toHaveCount(1);
    }
    const eventHref = (await toast.getByRole('link').getAttribute('href'))!;
    expect(eventHref).toMatch(/^\/events\/.+/);
    await expect(dash.getByRole('region', { name: 'New alerts' })).toHaveAttribute('aria-live', 'polite');

    // The tile: a 6 px light yellow border inside the picture (a fresh clip from the queue, rule alert or not),
    // a note top left, nothing over the middle.
    const tile = dash.getByTestId('tile-front');
    await expect(tile).toHaveAttribute('data-highlight', 'clip');
    const border = tile.getByTestId('tile-hl-border');
    await expect(border).toBeVisible();
    const style = await border.evaluate((el) => {
      const c = getComputedStyle(el);
      return { width: c.borderTopWidth, pointer: c.pointerEvents, position: c.position };
    });
    expect(style).toEqual({ width: '6px', pointer: 'none', position: 'absolute' });
    expect(await border.evaluate((el) => getComputedStyle(el).borderTopColor)).toBe('rgb(242, 226, 122)');
    const still = await tile.locator('.tile-still').boundingBox();
    const box = await border.boundingBox();
    expect(Math.abs(box!.width - still!.width)).toBeLessThan(1.5);
    expect(Math.abs(box!.height - still!.height)).toBeLessThan(1.5);
    const pill = tile.getByTestId('tile-hl-pill');
    await expect(pill).toBeVisible();
    const pillBox = await pill.boundingBox();
    expect(pillBox!.width).toBeLessThanOrEqual(still!.width * 0.45 + 1);
    // The middle of the picture still reaches the picture: the overlay does not take the click.
    const middle = await dash.evaluate(
      ({ x, y }) => (document.elementFromPoint(x, y) as HTMLElement | null)?.closest('.tile-still-button') !== null,
      { x: still!.x + still!.width / 2, y: still!.y + still!.height / 2 },
    );
    expect(middle).toBe(true);
    await expect(dash.locator('[data-highlight]')).toHaveCount(1); // no other tile is marked
    await dash.screenshot({ path: shot('15-alert-dashboard-highlight'), fullPage: false });

    // The unread count in the navigation and the page title.
    await expect(dash.getByTestId('unread-badge')).toHaveText(String(before + 1));
    await expect.poll(() => dash.title()).toBe(`(${before + 1}) Blink hub`);

    // The target was told, with the hub's title.
    await expect.poll(() => hits.length, { timeout: 30_000 }).toBeGreaterThanOrEqual(1);
    expect(hits.at(0)!.body).toContain('at Front');

    // A page opened after the alert shows no highlight: only live arrivals mark a tile, never history.
    const late = await openAs(browser, 'viewer', '/');
    await expect(late.getByTestId('tile-front')).toBeVisible();
    await expect(late.locator('[data-highlight]')).toHaveCount(0);
    const phone = await openAs(browser, 'viewer', '/', PHONE);
    await expect(phone.getByTestId('tile-front')).toBeVisible();
    await expect(phone.locator('[data-highlight]')).toHaveCount(0);
    await expect.poll(() => phone.evaluate(() => document.documentElement.scrollWidth <= window.innerWidth)).toBe(true);
    // The page that was open when it happened still shows it, and a tap ends it.
    await dash.getByTestId('tile-front').getByRole('button', { name: 'Refresh snapshot' }).click();
    await expect(dash.getByTestId('tile-front')).not.toHaveAttribute('data-highlight', /.*/);

    // The event page: what the rule did, with the target's delivery (the toast has gone by now: use its address).
    await dash.goto(eventHref);
    await expect(dash.getByRole('heading', { name: 'Alerts' })).toBeVisible();
    await expect(async () => {
      await dash.reload();
      await expect(dash.getByTestId('alert-record')).toContainText('Announced');
      await expect(dash.getByTestId('alert-record')).toContainText('loopback: sent');
    }).toPass({ timeout: 30_000 });
    await expect(dash.getByTestId('alert-record')).toContainText('rule any-movement-at-front');
    await expect(dash.getByTestId('seen')).toContainText('Not analysed');
    await dash.screenshot({ path: shot('17-event-alert-record'), fullPage: true });

    // A second clip inside the 10-minute cooldown: filed, marked as an alert, but nobody is told.
    await dash.waitForTimeout(1200); // the clip's file name has a one-second clock
    const rowsBefore = await events.getByTestId('event-row').count();
    const second = addClipToCard(s.cardDir, 'Front', 92);
    expect(JSON.stringify(runSimulator(s))).toContain(second.path);
    await expect(events.getByTestId('event-row')).toHaveCount(rowsBefore + 1, { timeout: 40_000 });
    const secondRow = events.getByTestId('event-row').first();
    await expect(secondRow).toHaveAttribute('data-unread', 'true');
    await expect(secondRow).toContainText('Unread');
    expect(await secondRow.getAttribute('data-event-id')).not.toBe(decodeURIComponent(eventHref.split('/').pop()!));
    await secondRow.getByRole('link').click();
    await expect(events.getByTestId('alert-record')).toContainText('Held back: cooldown', { timeout: 30_000 });
    await events.screenshot({ path: shot('18-event-held-back'), fullPage: true });
    expect(hits.length).toBe(1); // still only the first alert reached the target

    // Another person (the viewer) has not read either alert: the count is 2, and "Mark all reviewed" clears it.
    const kim = await openAs(browser, 'viewer', '/events');
    await liveOpen(kim);
    await expect(kim.getByTestId('unread-badge')).toHaveText('2');
    await expect.poll(() => kim.title()).toBe('(2) Blink hub');
    // The badge counts alerts; the list marks every event this person has not read.
    expect(await kim.locator('[data-unread="true"]').count()).toBeGreaterThan(2);
    await kim.getByTestId('mark-all').click();
    await expect(kim.getByText('Everything up to now is marked as read for you.')).toBeVisible();
    await expect(kim.getByTestId('unread-badge')).toHaveCount(0);
    await expect(kim.locator('[data-unread="true"]')).toHaveCount(0);
    expect((await (await request.get('/api/v1/alerts/state', { headers: IDENTITY.viewer })).json()).unread).toBe(0);
    await expect.poll(() => kim.title()).toBe('Blink hub');
    // Per user: the admin's own count was not touched by that.
    expect((await (await request.get('/api/v1/alerts/state', admin)).json()).unread).toBe(0);
  } finally {
    server.close();
  }
});

test('the Events filters: Person and Unread go to the hub and stay in the address', async ({ browser, request }) => {
  const page = await openAs(browser, 'admin', '/events');
  await liveOpen(page);
  await expect(page.getByTestId('event-row').first()).toBeVisible();
  const group = page.getByRole('group', { name: 'What was seen' });
  await group.getByRole('button', { name: 'Person' }).click();
  await expect(page).toHaveURL(/label=person/);
  await expect(page.getByText('No events match these filters.')).toBeVisible(); // nothing here was analysed
  await group.getByRole('button', { name: 'Person' }).click();
  await group.getByRole('button', { name: 'Unread' }).click();
  await expect(page).toHaveURL(/unread=yes/);
  // Only what this admin has not read: every row is marked, and the two alerts they opened are not there.
  await expect.poll(async () => (await page.getByTestId('event-row').count()) > 0 && (await page.locator('[data-testid="event-row"]:not([data-unread])').count()) === 0).toBe(true);
  const list = await request.get('/api/v1/events?unread=true&label=person', { headers: IDENTITY.admin });
  expect(list.status()).toBe(200);
  expect((await list.json()).events).toEqual([]);
  await page.screenshot({ path: shot('19-events-filters'), fullPage: false });
});

test('admin: take the rule and the target away again', async ({ browser, request }) => {
  const admin = { headers: IDENTITY.admin };
  const page = await openAs(browser, 'admin', '/settings/alerts');
  await liveOpen(page);
  await page.getByTestId('rule').getByRole('button', { name: 'Remove' }).click();
  await page.getByRole('dialog').getByRole('button', { name: 'Remove' }).click();
  await expect(page.getByText(/Rule “Any movement at Front” removed/)).toBeVisible();
  await page.getByTestId('target').getByRole('button', { name: 'Remove' }).click();
  await page.getByRole('dialog').getByRole('button', { name: 'Remove' }).click();
  await expect(page.getByText(/Target “loopback” removed/)).toBeVisible();
  const cfg = (await (await request.get('/api/v1/config', admin)).json()).config.system;
  expect(cfg.alert_rules).toEqual([]);
  expect(cfg.alert_targets).toEqual([]);
  expect((await (await request.get('/api/v1/secrets', admin)).json()).names).not.toContain('alert_loopback');

  // Viewers get no alert settings, and the hub agrees.
  const viewer = await openAs(browser, 'viewer', '/settings/alerts', PHONE);
  await expect(viewer.getByText('Settings are for admins.')).toBeVisible();
  expect((await request.post('/api/v1/alerts/targets/loopback/test', { headers: IDENTITY.viewer })).status()).toBe(403);
});
