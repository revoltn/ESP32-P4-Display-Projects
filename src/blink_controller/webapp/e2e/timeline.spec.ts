// The Timeline page in a real browser against the real hub, filled with about nine days of made-up events
// (hub/tools/seed_timeline.py: ~2,000 events borrowing the fake card's clips, stills and thumbnails). Runs after
// the other specs because it adds events. Drags to zoom, hovers, clicks, plays, edits the dates, follows a new clip
// arriving live, and checks the phone layout with real touch input. Screenshots 23 to 30.

import { join } from 'node:path';
import { expect, test, type Browser, type BrowserContextOptions, type Locator, type Page } from '@playwright/test';
import { addClipToCard, IDENTITY, pageErrors, proxyUrl, runSimulator, shot, state, uv } from './hub';

test.describe.configure({ mode: 'serial' });

test.afterEach(() => {
  expect(pageErrors, 'script errors in the page').toEqual([]);
});

const DESKTOP: BrowserContextOptions = { viewport: { width: 1280, height: 900 }, colorScheme: 'dark' };
const PHONE: BrowserContextOptions = { viewport: { width: 380, height: 800 }, deviceScaleFactor: 2, isMobile: true, hasTouch: true, colorScheme: 'dark' };

let seeded: { events: number; counts: Record<string, number> };

test.beforeAll(() => {
  const s = state();
  const res = uv(['run', 'python', 'tools/seed_timeline.py', '--data', join(s.runDir, 'data'), '--share', join(s.runDir, 'share'), '--per-day', '90']);
  seeded = JSON.parse(res.stdout) as typeof seeded;
  expect(seeded.events).toBeGreaterThan(1500);
});

async function open(browser: Browser, role: 'viewer' | 'admin', path: string, options: BrowserContextOptions = DESKTOP): Promise<Page> {
  const ctx = await browser.newContext({ ...options, baseURL: proxyUrl(role) });
  const page = await ctx.newPage();
  page.on('pageerror', (err) => pageErrors.push(`${path}: ${err.message}`));
  page.on('console', (msg) => {
    if (msg.type() === 'error' && !/Failed to load resource/.test(msg.text())) pageErrors.push(`${path}: console: ${msg.text()}`);
  });
  // Long main-thread tasks while the page is used: the timeline must stay smooth with this many bars.
  await page.addInitScript(() => {
    const w = window as unknown as { __long: number[] };
    w.__long = [];
    try {
      new PerformanceObserver((list) => {
        for (const e of list.getEntries()) w.__long.push(Math.round(e.duration));
      }).observe({ type: 'longtask', buffered: true });
    } catch {
      // not supported
    }
  });
  await page.goto(path);
  return page;
}

async function ready(page: Page) {
  await expect(page.getByTestId('live-status')).toHaveAttribute('data-status', 'open');
  await expect(page.locator('.tl-bar').first()).toBeVisible();
  await expect(page.getByText('Updating…')).toHaveCount(0);
}

const rangeText = (page: Page) => page.getByTestId('tl-range-text').innerText();
const longTasks = (page: Page) => page.evaluate(() => (window as unknown as { __long: number[] }).__long.splice(0));

/** A bar of this colour with a clip and a picture, fully inside the tracks. */
async function barOf(page: Page, colour: 'green' | 'yellow' | 'grey'): Promise<Locator> {
  const box = (await page.getByTestId('tl-tracks').boundingBox())!;
  const bars = page.locator(`[data-testid="tl-bar"][data-colour="${colour}"]:not(.tl-marker)`);
  const n = await bars.count();
  for (let i = 0; i < n; i++) {
    const b = await bars.nth(i).boundingBox();
    if (b && b.x > box.x + 20 && b.x + b.width < box.x + box.width - 20) return bars.nth(i);
  }
  throw new Error(`no ${colour} bar in view`);
}

test('24 hours of dense data: one row per camera, three colours, the legend and the zone; typed answer from the hub', async ({ browser, request }) => {
  const now = Date.now() / 1000;
  const api = await request.get(`/api/v1/timeline?from=${Math.floor(now - 9.5 * 86400)}&to=${Math.ceil(now)}`, { headers: IDENTITY.viewer });
  expect(api.status()).toBe(200);
  const body = (await api.json()) as { events: { kind: string; alert: boolean; labels: unknown[] }[]; truncated: boolean; cap: number; counts: Record<string, number> };
  expect(body.truncated).toBe(false);
  expect(body.cap).toBe(5000);
  expect(body.events.length).toBeGreaterThanOrEqual(seeded.events);
  expect(Object.keys(body.counts).sort()).toEqual(['back_yard', 'doorbell', 'front', 'side']);

  const t0 = Date.now();
  const page = await open(browser, 'viewer', '/timeline');
  await ready(page);
  const firstPaintMs = Date.now() - t0;
  await expect(page.getByRole('navigation', { name: 'Main' }).getByRole('link', { name: 'Timeline' })).toHaveClass(/active/);
  await expect(page.locator('.tl-track')).toHaveCount(4);
  await expect(page.getByTestId('tl-zone')).toHaveText('Times in Australia/Brisbane');
  await expect(page.getByRole('button', { name: '24 h' })).toHaveAttribute('aria-pressed', 'true');
  for (const c of ['blue', 'green', 'yellow', 'grey']) await expect(page.locator(`.tl-tracks [data-colour="${c}"]`).first()).toBeVisible();
  await expect(page.locator('.tl-marker').first()).toBeVisible(); // a doorbell press
  await expect(page.locator('.tl-marker').first()).toHaveAttribute('data-colour', 'blue');
  await expect(page.locator('.tl-now')).toBeVisible();
  // Every event in range is drawn once, as a bar or inside a cluster.
  const drawn = await page.evaluate(() => {
    let n = 0;
    for (const el of document.querySelectorAll<HTMLElement>('.tl-tracks [data-key]')) {
      n += el.dataset.testid === 'tl-cluster' ? Number(/^(\d+) events/.exec(el.getAttribute('aria-label') ?? '')?.[1] ?? 0) : 1;
    }
    const counts = [...document.querySelectorAll('[data-testid^="tl-count-"]')].reduce((s, el) => s + Number(el.textContent), 0);
    return { n, counts };
  });
  expect(drawn.n).toBe(drawn.counts);
  expect(drawn.n).toBeGreaterThan(120);
  await page.screenshot({ path: shot('23-timeline-24h') });
  const long = await longTasks(page);
  test.info().annotations.push({ type: 'perf', description: `first bars after ${firstPaintMs} ms; long tasks while loading: ${JSON.stringify(long)}; ${drawn.n} events in 24 h` });

  // Admins see the same page.
  const admin = await open(browser, 'admin', '/timeline');
  await ready(admin);
  await expect(admin.locator('.tl-track')).toHaveCount(4);
  await admin.context().close();
  await page.context().close();
});

test('drag over the bars zooms in; Esc cancels; Ctrl+wheel zooms; Back; the address keeps the range', async ({ browser }) => {
  const page = await open(browser, 'viewer', '/timeline');
  await ready(page);
  const before = await rangeText(page);
  const tracks = (await page.getByTestId('tl-tracks').boundingBox())!;
  const y = tracks.y + 46 + 20; // the first row
  const x0 = tracks.x + tracks.width * 0.55;
  const x1 = tracks.x + tracks.width * 0.75;

  // Esc during a drag leaves the range as it was.
  await page.mouse.move(x0, y);
  await page.mouse.down();
  await page.mouse.move(x1, y, { steps: 6 });
  await expect(page.getByTestId('tl-selection')).toBeVisible();
  await page.keyboard.press('Escape');
  await expect(page.getByTestId('tl-selection')).toHaveCount(0);
  await page.mouse.up();
  expect(await rangeText(page)).toBe(before);

  await page.mouse.move(x0, y);
  await page.mouse.down();
  await page.mouse.move(x1, y, { steps: 10 });
  await expect(page.getByTestId('tl-selection')).toBeVisible();
  await page.screenshot({ path: shot('24-timeline-drag-select') });
  await page.mouse.up();
  await expect.poll(() => rangeText(page)).not.toBe(before);
  await expect(page.getByRole('checkbox', { name: 'Follow now' })).not.toBeChecked();
  await expect(page).toHaveURL(/from=\d{4}-\d\d-\d\dT\d\d%3A\d\d.*&to=/);
  const zoomed = await rangeText(page);
  await ready(page);
  await page.mouse.move(tracks.x + tracks.width / 2, tracks.y + tracks.height + 300); // away: no hover card in the picture
  await page.screenshot({ path: shot('25-timeline-zoomed') });

  // The link restores the same range.
  const url = page.url();
  const again = await open(browser, 'viewer', url.replace(/^https?:\/\/[^/]+/, ''));
  await ready(again);
  expect(await rangeText(again)).toBe(zoomed);
  await again.context().close();

  // Ctrl + wheel zooms around the pointer; a plain wheel scrolls the page and shows the hint.
  await page.mouse.move(tracks.x + tracks.width / 2, y);
  await page.keyboard.down('Control');
  await page.mouse.wheel(0, -300);
  await page.keyboard.up('Control');
  await expect.poll(() => rangeText(page)).not.toBe(zoomed);
  await page.mouse.wheel(0, 100);
  await expect(page.locator('.tl-hint')).toBeVisible();

  // Back, twice: the zoom by wheel, then the drag.
  await page.getByTestId('tl-back').click();
  await expect.poll(() => rangeText(page)).toBe(zoomed);
  await page.getByTestId('tl-back').click();
  await expect.poll(() => rangeText(page)).toBe(before);
  const long = await longTasks(page);
  test.info().annotations.push({ type: 'perf', description: `long tasks during drag/wheel: ${JSON.stringify(long)}` });
  expect(Math.max(0, ...long)).toBeLessThan(400);
  await page.context().close();
});

test('hover shows a preview card with the thumbnail; empty track shows the time', async ({ browser }) => {
  const page = await open(browser, 'viewer', '/timeline?last=6h');
  await ready(page);
  const bar = await barOf(page, 'yellow');
  const b = (await bar.boundingBox())!;
  await page.mouse.move(b.x + b.width / 2, b.y + b.height / 2);
  const card = page.getByTestId('tl-hover-card');
  await expect(card).toBeVisible();
  await expect(card).toContainText(/(Person|Vehicle|Animal).* at /);
  await expect(card).toContainText(/\d+%/);
  await expect.poll(() => card.locator('img').evaluate((i: HTMLImageElement) => i.complete && i.naturalWidth > 0)).toBe(true);
  await page.screenshot({ path: shot('26-timeline-hover') });

  const side = (await page.getByTestId('tl-track-side').boundingBox())!;
  for (let x = side.x + 5; x < side.x + side.width; x += 7) {
    await page.mouse.move(x, side.y + 3);
    if (await page.getByTestId('tl-time-tip').isVisible()) break;
  }
  await expect(page.getByTestId('tl-time-tip')).toContainText(/\d\d:\d\d:\d\d · Side/);
  await page.context().close();
});

test('click a bar: the detail panel with the picture and boxes, Play inline, earlier and later, Open event', async ({ browser }) => {
  const page = await open(browser, 'viewer', '/timeline?last=6h');
  await ready(page);
  const bar = await barOf(page, 'yellow');
  const id = await bar.getAttribute('data-event-id');
  await bar.click();
  await expect(bar).toHaveClass(/tl-selected/);
  await expect(page).toHaveURL(new RegExp(`ev=${id}`));
  const detail = page.getByTestId('tl-detail');
  await expect(detail.getByTestId('seen-picture')).toBeVisible();
  await expect(detail.getByTestId('seen-box').first()).toBeVisible();
  await expect(detail).toContainText(/(Person|Vehicle|Animal) \d+%/);

  await detail.getByTestId('tl-play').click();
  const video = detail.getByTestId('clip');
  await expect(video).toBeVisible();
  const canPlay = await video.evaluate((v: HTMLVideoElement) => v.canPlayType('video/mp4; codecs="avc1.42E01E, mp4a.40.2"'));
  expect(canPlay, 'this browser cannot play H.264; run with E2E_CHANNEL=msedge or chrome').not.toBe('');
  await expect.poll(() => video.evaluate((v: HTMLVideoElement) => v.currentTime), { timeout: 15_000 }).toBeGreaterThan(0.5);
  await page.evaluate(() => window.scrollTo(0, 0)); // the sticky top bar stays at the top of a full-page picture
  await page.mouse.move(0, 0);
  await page.screenshot({ path: shot('27-timeline-detail-player'), fullPage: true });

  // Later on all cameras, then earlier on this camera: the selection moves and the timeline follows.
  await detail.getByTestId('tl-next-all').click();
  await expect.poll(() => page.locator('.tl-selected').getAttribute('data-event-id')).not.toBe(id);
  const later = await page.locator('.tl-selected').getAttribute('data-event-id');
  await detail.getByTestId('tl-prev-camera').click();
  await expect.poll(() => page.locator('.tl-selected').getAttribute('data-event-id')).not.toBe(later);

  // Walking back to before the range moves the range.
  const before = await rangeText(page);
  for (let i = 0; i < 40 && (await rangeText(page)) === before; i++) await detail.getByTestId('tl-prev-all').click();
  expect(await rangeText(page)).not.toBe(before);
  await expect(page.locator('.tl-selected')).toBeVisible();

  const selected = await page.locator('.tl-selected').getAttribute('data-event-id');
  await detail.getByTestId('tl-open-event').click();
  await expect(page).toHaveURL(new RegExp(`/events/${selected}$`));
  await expect(page.getByTestId('event-when')).toBeVisible();
  await page.context().close();
});

test('dates, presets, 7 days with clusters that zoom in on click', async ({ browser }) => {
  const page = await open(browser, 'viewer', '/timeline');
  await ready(page);
  // Typing the dates: yesterday 06:00 to 12:00 in Brisbane.
  const ymd = new Intl.DateTimeFormat('en-CA', { timeZone: 'Australia/Brisbane' }).format(new Date(Date.now() - 86400000));
  await page.getByTestId('tl-from').fill(`${ymd}T06:00`);
  await page.getByTestId('tl-to').fill(`${ymd}T12:00`);
  await expect(page.getByTestId('tl-range-text')).toHaveText(/06:00 – 12:00$/);
  await ready(page);

  await page.getByRole('button', { name: '7 d' }).click();
  await ready(page);
  const clusters = page.getByTestId('tl-cluster');
  await expect(clusters.first()).toBeVisible();
  expect(await clusters.count()).toBeGreaterThan(10);
  // A date over each day (seven, and the part day when there is room for its label).
  expect(await page.locator('.tl-date').count()).toBeGreaterThanOrEqual(7);
  // Every day of the week has events (the 24 h data must have been replaced by the 7 d answer).
  expect(await page.locator('[data-testid="tl-track-front"] [data-key]').count()).toBeGreaterThan(20);
  await expect(page.locator('.tl-date').first()).toHaveText(/^\w{3} \d{1,2} \w{3}$/);
  await page.mouse.move(0, 0);
  await page.screenshot({ path: shot('28-timeline-7d-clustered') });
  const long = await longTasks(page);
  test.info().annotations.push({ type: 'perf', description: `7 d: ${await page.locator('.tl-tracks [data-key]').count()} elements; long tasks: ${JSON.stringify(long)}` });

  const before = await rangeText(page);
  const c = clusters.nth(Math.floor((await clusters.count()) / 2));
  await c.click();
  await expect.poll(() => rangeText(page)).not.toBe(before);
  await page.getByRole('button', { name: 'Yesterday' }).click();
  await expect(page.getByTestId('tl-range-text')).toHaveText(/00:00 – 24:00$/);
  await page.context().close();
});

test('live: a new clip shows up while following now, without a reload', async ({ browser }) => {
  const page = await open(browser, 'viewer', '/timeline?last=1h');
  await ready(page).catch(() => undefined); // the last hour may be empty
  await expect(page.getByTestId('live-status')).toHaveAttribute('data-status', 'open');
  const before = await page.locator('[data-testid="tl-track-front"] [data-key]').count();
  const s = state();
  addClipToCard(s.cardDir, 'Front');
  runSimulator(s);
  await expect.poll(() => page.locator('[data-testid="tl-track-front"] [data-key]').count(), { timeout: 30_000 }).toBeGreaterThan(before);
  await page.context().close();
});

test('export: the dialog counts the clips; the ZIP holds the clips, export.csv with hashes and index.html; it is logged', async ({ browser, request }) => {
  // Viewers have no Export button.
  const viewer = await open(browser, 'viewer', '/timeline?last=6h');
  await ready(viewer);
  await expect(viewer.getByTestId('tl-export')).toHaveCount(0);
  await viewer.context().close();

  const page = await open(browser, 'admin', '/timeline?last=6h&hide=side');
  await ready(page);
  await page.getByTestId('tl-export').click();
  const dialog = page.getByTestId('export-dialog');
  await expect(dialog).toBeVisible();
  await expect(dialog.getByRole('checkbox', { name: 'Side' })).not.toBeChecked();
  await expect(dialog.getByTestId('export-summary')).toContainText(/\d+ clips?, [\d.]+ (KB|MB) in all/);
  await expect(page.getByTestId('export-folder')).toBeVisible(); // Edge and Chrome can write into a folder
  await page.screenshot({ path: shot('31-timeline-export-dialog') });
  const summary = await dialog.getByTestId('export-summary').innerText();
  const clips = Number(/^(\d+) clip/.exec(summary)![1]);

  const [download] = await Promise.all([page.waitForEvent('download'), page.getByTestId('export-zip').click()]);
  expect(download.suggestedFilename()).toMatch(/^blink-export_\d{4}-\d\d-\d\d_\d{4}_to_\d{4}-\d\d-\d\d_\d{4}\.zip$/);
  const file = await download.path();
  const check = uv([
    'run', 'python', '-c',
    'import sys, zipfile, csv, io, hashlib, json; z = zipfile.ZipFile(sys.argv[1]); assert z.testzip() is None; ' +
      'rows = list(csv.DictReader(io.StringIO(z.read("export.csv").decode("utf-8-sig")))); ' +
      'files = [r for r in rows if r["file"]]; ok = all(hashlib.sha256(z.read(r["file"])).hexdigest() == r["sha256"] for r in files[:5]); ' +
      'print(json.dumps({"names": len(z.namelist()), "clips": len(files), "cameras": sorted({r["camera"] for r in rows}), "hash_ok": ok, ' +
      '"index": "index.html" in z.namelist(), "stored": all(i.compress_type == 0 for i in z.infolist())}))',
    file,
  ]);
  const zipInfo = JSON.parse(check.stdout) as { names: number; clips: number; cameras: string[]; hash_ok: boolean; index: boolean; stored: boolean };
  expect(zipInfo).toMatchObject({ clips, hash_ok: true, index: true, stored: true });
  expect(zipInfo.cameras).not.toContain('side');
  await expect(dialog.getByText(/The download has started/)).toBeVisible();

  const log = (await (await request.get('/api/v1/events?kind=system&limit=20', { headers: IDENTITY.admin })).json()) as { events: { code: string; message: string }[] };
  expect(log.events.find((e) => e.code === 'export')?.message).toMatch(new RegExp(`^alex exported ${clips} clips`));
  await page.context().close();
});

test('phone, 380 px: readable rows, stacked inputs, touch drag zooms, the detail is a bottom sheet', async ({ browser }) => {
  const page = await open(browser, 'viewer', '/timeline', PHONE);
  await ready(page);
  await expect.poll(() => page.evaluate(() => document.documentElement.scrollWidth <= window.innerWidth)).toBe(true);
  await expect(page.locator('.tl-track')).toHaveCount(4);
  const from = (await page.getByTestId('tl-from').boundingBox())!;
  const to = (await page.getByTestId('tl-to').boundingBox())!;
  expect(to.y).toBeGreaterThan(from.y + from.height - 1); // stacked
  await page.screenshot({ path: shot('29-timeline-phone'), fullPage: true });

  // A real touch drag sideways over the bars (Chromium turns touches into pointer events; touch-action: pan-y).
  const before = await rangeText(page);
  await page.getByTestId('tl-tracks').scrollIntoViewIfNeeded();
  const tracks = (await page.getByTestId('tl-tracks').boundingBox())!;
  const y = tracks.y + 46 + 21;
  expect(y).toBeLessThan(800);
  const cdp = await page.context().newCDPSession(page);
  const touch = (type: 'touchStart' | 'touchMove' | 'touchEnd', x: number) => cdp.send('Input.dispatchTouchEvent', { type, touchPoints: type === 'touchEnd' ? [] : [{ x, y }] });
  await touch('touchStart', tracks.x + tracks.width * 0.3);
  for (let i = 1; i <= 8; i++) await touch('touchMove', tracks.x + tracks.width * (0.3 + 0.05 * i));
  await touch('touchEnd', tracks.x + tracks.width * 0.7);
  await expect.poll(() => rangeText(page)).not.toBe(before);
  await ready(page);

  // Tap a bar: the sheet comes up from the bottom.
  const bar = page.locator('[data-testid="tl-bar"]:not(.tl-marker)').first();
  const b = (await bar.boundingBox())!;
  await page.touchscreen.tap(b.x + b.width / 2, b.y + b.height / 2);
  const sheet = page.getByTestId('tl-detail');
  await expect(sheet).toBeVisible();
  await expect(sheet).toHaveCSS('position', 'fixed');
  const sb = (await sheet.boundingBox())!;
  expect(Math.round(sb.y + sb.height)).toBe(800);
  await expect(sheet.getByTestId('tl-open-event')).toBeVisible();
  await page.waitForTimeout(400); // the picture
  await page.screenshot({ path: shot('30-timeline-phone-sheet') });
  await sheet.getByRole('button', { name: 'Close the details' }).click();
  await expect(sheet).toHaveCount(0);
  await page.context().close();
});
