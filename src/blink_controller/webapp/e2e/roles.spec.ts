// Roles, the Origin rule, security headers, People and Activity (kents_plan_v02 2.1 and 2.2) in a real browser
// against the real hub. Each role has its own stand-in proxy (e2e/proxy.ts), so each role is its own origin:
// that makes "a page on another site" easy to play. Every page runs under the hub's Content-Security-Policy and
// any violation fails the test (hub.ts, watch). Screenshots 50 to 55.

import { readFileSync } from 'node:fs';
import http from 'node:http';
import { join } from 'node:path';
import type { AddressInfo } from 'node:net';
import { expect, test, type APIRequestContext } from '@playwright/test';
import { IDENTITY, openAs, pageErrors, proxyUrl, shot, state } from './hub';

test.describe.configure({ mode: 'serial' });

test.afterEach(() => {
  expect(pageErrors, 'script errors or CSP violations in the page').toEqual([]);
});

const admin = { headers: IDENTITY.admin };

async function firstEvent(request: APIRequestContext): Promise<string> {
  const res = await request.get('/api/v1/events?limit=1', admin);
  const id = (await res.json()).events[0]?.id as string | undefined;
  expect(id, 'the simulator filed at least one clip').toBeTruthy();
  return id!;
}

async function readBefore(request: APIRequestContext): Promise<number> {
  return (await (await request.get('/api/v1/alerts/state', admin)).json()).read_before as number;
}

test('every kind of answer carries the security headers', async ({ request }) => {
  const html = await (await request.get('/', { headers: IDENTITY.viewer })).text();
  const script = /<script type="module" crossorigin src="([^"]+)"/.exec(html)![1]!;
  for (const [path, cache] of [
    ['/', 'no-cache'],
    ['/api/v1/me', 'no-store'],
    [script, 'private, max-age=31536000, immutable'],
    ['/healthz', 'no-cache'],
  ] as const) {
    const res = await request.get(path, { headers: IDENTITY.viewer });
    const h = res.headers();
    expect(h['content-security-policy'], path).toContain("default-src 'self'");
    expect(h['content-security-policy'], path).toContain("frame-ancestors 'none'");
    expect(h['content-security-policy'], path).toMatch(/connect-src 'self' ws:\/\/127\.0\.0\.1:\d+ wss:\/\/127\.0\.0\.1:\d+/);
    expect(h['x-content-type-options'], path).toBe('nosniff');
    expect(h['referrer-policy'], path).toBe('same-origin');
    expect(h['permissions-policy'], path).toContain('microphone=(self)');
    expect(h['cross-origin-opener-policy'], path).toBe('same-origin');
    expect(h['cache-control'], path).toBe(cache);
  }
  // Refusals carry them too.
  const refused = await request.get('/api/v1/config', { headers: IDENTITY.viewer });
  expect(refused.status()).toBe(403);
  expect(refused.headers()['x-frame-options']).toBe('DENY');
});

test('family: snapshot, snooze, pin and export are offered, and the hub accepts them', async ({ browser, request }) => {
  const page = await openAs(browser, 'family', '/');
  await expect(page.getByTestId('live-status')).toHaveAttribute('data-status', 'open');
  await expect(page.getByTestId('role')).toHaveText('family');
  const front = page.getByTestId('tile-front');
  await front.getByRole('button', { name: 'Refresh snapshot' }).click();
  await expect(front.getByText(/Snapshots come from Blink, which is not set up/)).toBeVisible(); // the hub let it through to Blink
  await page.screenshot({ path: shot('50-family-dashboard'), fullPage: true });

  await page.locator('summary[aria-label^="Alert settings"]').click();
  const snooze = page.getByTestId('snooze-all');
  await snooze.getByRole('button', { name: 'All alerts off for 1 hour' }).click();
  await expect(snooze).toContainText('All alerts are held back until');
  await expect(snooze).toContainText('by fay'); // the sign-in name until system.people names this person
  await page.screenshot({ path: shot('51-family-bell-snooze') });
  await snooze.getByRole('button', { name: 'End now' }).click();
  await expect(snooze).toContainText('Hold back every alert');
  expect((await (await request.get('/api/v1/alerts/state', admin)).json()).snoozes).toHaveLength(0);

  const id = await firstEvent(request);
  await page.goto(`/events/${id}`);
  await expect(page.getByTestId('pin')).toHaveText('Pin');
  await expect(page.getByTestId('delete')).toHaveCount(0);
  await page.getByTestId('pin').click();
  await expect(page.getByTestId('pin')).toHaveText('Unpin');
  await page.screenshot({ path: shot('52-family-event'), fullPage: true });
  await page.getByTestId('pin').click();
  await expect(page.getByTestId('pin')).toHaveText('Pin');

  await page.goto('/timeline');
  await expect(page.getByTestId('tl-export')).toBeVisible();
  await page.goto('/settings');
  await expect(page.getByText(/as family you can also snooze alerts/)).toBeVisible();
  await page.goto('/system');
  await expect(page.locator('#blink')).toBeVisible();
  await expect(page.getByTestId('activity')).toHaveCount(0);

  // What the role may not do, asked for straight from the page: the hub says no.
  const refused = await page.evaluate(async (eventId) => {
    const del = await fetch(`/api/v1/events/${eventId}`, { method: 'DELETE' });
    const audit = await fetch('/api/v1/audit');
    return [[del.status, (await del.json()).error], [audit.status, (await audit.json()).error]];
  }, id);
  expect(refused).toEqual([[403, 'admin_required'], [403, 'admin_required']]);
  await page.context().close();
});

test('viewer: no snapshot, snooze, pin or export, and the hub refuses them when asked anyway', async ({ browser, request }) => {
  const id = await firstEvent(request);
  const page = await openAs(browser, 'viewer', '/');
  await expect(page.getByTestId('live-status')).toHaveAttribute('data-status', 'open');
  await expect(page.getByTestId('tile-front').getByRole('button', { name: 'Live', exact: true })).toBeVisible();
  await expect(page.getByRole('button', { name: 'Refresh snapshot' })).toHaveCount(0);
  await page.locator('summary[aria-label^="Alert settings"]').click();
  await expect(page.getByText('Alerts in this browser')).toBeVisible();
  await expect(page.getByTestId('snooze-all')).toHaveCount(0);
  await page.goto(`/events/${id}`);
  await expect(page.getByTestId('review')).toBeVisible();
  await expect(page.getByTestId('pin')).toHaveCount(0);
  await page.screenshot({ path: shot('53-viewer-event'), fullPage: true });
  await page.goto('/timeline');
  await expect(page.getByRole('heading', { name: 'Timeline' })).toBeVisible();
  await expect(page.getByTestId('tl-export')).toHaveCount(0);

  const codes = await page.evaluate(async (eventId) => {
    const send = async (method: string, url: string, body?: unknown) => {
      const res = await fetch(url, { method, headers: { 'Content-Type': 'application/json' }, body: body === undefined ? undefined : JSON.stringify(body) });
      return [res.status, (await res.json()).error];
    };
    return [
      await send('POST', '/api/v1/alerts/snooze', { scope: 'all', minutes: 5 }),
      await send('POST', '/api/v1/cameras/front/still/refresh'),
      await send('PATCH', `/api/v1/events/${eventId}`, { pinned: true }),
      await send('GET', `/api/v1/export/plan?from=0&to=60`),
    ];
  }, id);
  expect(codes).toEqual([[403, 'family_required'], [403, 'family_required'], [403, 'family_required'], [403, 'export_not_allowed']]);
  await page.context().close();
});

test('a page on another site cannot change anything, even while its visitor is signed in', async ({ browser, request }) => {
  // A hostile page, served from another origin on this machine (a public site would be stopped earlier by the
  // browser's own private-network protection, before the hub saw anything), posts to the hub through the admin's
  // stand-in proxy, as a real one would while its visitor is signed in: the browser sends it (no-cors, no body to
  // check), the proxy adds the admin's identity, and only the hub's Origin rule stands in the way.
  const site = http.createServer((_req, res) => res.writeHead(200, { 'Content-Type': 'text/html' }).end('<!doctype html><title>hostile</title>'));
  await new Promise<void>((resolve) => site.listen(0, '127.0.0.1', resolve));
  const before = await readBefore(request);
  const ctx = await browser.newContext();
  const attacker = await ctx.newPage();
  await attacker.goto(`http://127.0.0.1:${(site.address() as AddressInfo).port}/`);
  const outcome = await attacker.evaluate(async (target) => {
    try {
      await fetch(`${target}/api/v1/events/mark-all-reviewed`, { method: 'POST', mode: 'no-cors' });
      return 'opaque answer';
    } catch {
      return 'blocked'; // the answer carries Cross-Origin-Resource-Policy: same-origin, so the page cannot even see it
    }
  }, proxyUrl('admin'));
  expect(outcome).toBe('blocked');
  // It did reach the hub, which refused it for its origin (logged once per origin).
  const origin = `http://127.0.0.1:${(site.address() as AddressInfo).port}`;
  await expect.poll(() => readFileSync(join(state().runDir, 'hub.log'), 'utf8')).toContain(`refused a POST from the origin ${origin}`);
  await attacker.waitForTimeout(500);
  expect(await readBefore(request)).toBe(before); // the admin's "all read" mark did not move
  const audit = await (await request.get('/api/v1/audit?action=events_mark_all_reviewed&user=alex', admin)).json();
  expect(audit.rows).toHaveLength(0);
  await ctx.close();
  await new Promise<void>((resolve) => site.close(() => resolve()));
  // The same request from the admin's own pages goes through.
  const own = await openAs(browser, 'admin', '/');
  const status = await own.evaluate(async () => (await fetch('/api/v1/events/mark-all-reviewed', { method: 'POST' })).status);
  expect(status).toBe(200);
  expect(await readBefore(request)).toBeGreaterThan(before);
  await own.context().close();
});

test('admin: People gives a family member a name; Activity shows sign-ins and changes', async ({ browser, request }) => {
  const page = await openAs(browser, 'admin', '/settings/people');
  await page.getByLabel('Name shown').fill('Parent One');
  await expect(page.getByLabel('Id')).toHaveValue('parent-one');
  await page.getByLabel('Sign-in names').fill('fay');
  await page.getByLabel('Role').selectOption('family');
  await page.getByRole('button', { name: 'Add', exact: true }).click();
  await expect(page.getByText('Added Parent One.')).toBeVisible();
  await expect(page.getByTestId('person-parent-one')).toContainText('signs in as fay');
  await page.screenshot({ path: shot('54-settings-people'), fullPage: true });

  const family = await openAs(browser, 'family', '/');
  await expect(family.getByTestId('user')).toContainText('Parent One');
  await family.context().close();

  await page.goto('/system');
  const activity = page.getByTestId('activity');
  await expect(activity.getByRole('table')).toBeVisible();
  await expect(activity).toContainText('Changed settings');
  await expect(activity).toContainText('system.people');
  await expect(activity).toContainText('Signed in');
  await expect(activity).toContainText('Parent One');
  await activity.scrollIntoViewIfNeeded();
  await page.screenshot({ path: shot('55-system-activity'), fullPage: true });

  // Put it back.
  await page.goto('/settings/people');
  await page.getByTestId('person-parent-one').getByRole('button', { name: 'Remove' }).click();
  await page.getByRole('dialog').getByRole('button', { name: 'Remove' }).click();
  await expect(page.getByText('Removed Parent One.')).toBeVisible();
  const cfg = await (await request.get('/api/v1/config', admin)).json();
  expect(cfg.config.system.people).toEqual([]);
  await page.context().close();
});
