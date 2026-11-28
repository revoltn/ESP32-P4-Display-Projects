import { defineConfig, devices } from '@playwright/test';

// End-to-end tests against a real hub (../hub), started by e2e/global-setup.ts on 127.0.0.1 with
// its folders under webapp/_e2e/ (git-ignored) and serving webapp/dist. Run `npm run build` first.
//
//   npm run e2e                        start a hub, feed it with the display simulator, run the tests
//   E2E_CHANNEL=msedge npm run e2e     use an installed browser instead of Playwright's Chromium
//   E2E_SHOTS=<folder>                 where screenshots go (default _e2e/shots)
//   E2E_WEB_PORT / E2E_DEVICE_PORT     the hub's ports (default 18781 / 18780)

const webPort = Number(process.env.E2E_WEB_PORT ?? 18781);

export default defineConfig({
  testDir: 'e2e',
  timeout: 90_000,
  expect: { timeout: 15_000 },
  fullyParallel: false,
  workers: 1,
  retries: 0,
  reporter: [['list']],
  globalSetup: './e2e/global-setup.ts',
  globalTeardown: './e2e/global-teardown.ts',
  use: {
    baseURL: `http://127.0.0.1:${webPort}`,
    // Far from the hub on purpose: every time on screen must still be Brisbane time.
    timezoneId: 'America/New_York',
    locale: 'en-US',
    trace: 'off',
    screenshot: 'off',
    channel: process.env.E2E_CHANNEL || undefined,
  },
  projects: [{ name: 'chromium', use: { ...devices['Desktop Chrome'], viewport: { width: 1280, height: 900 }, channel: process.env.E2E_CHANNEL || undefined } }],
});
