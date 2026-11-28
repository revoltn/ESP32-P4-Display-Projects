import react from '@vitejs/plugin-react';
import { createHash } from 'node:crypto';
import { readdirSync, readFileSync, statSync } from 'node:fs';
import type { ClientRequest } from 'node:http';
import { join, relative, resolve, sep } from 'node:path';
import { build, type Plugin } from 'vite';
import { defineConfig } from 'vitest/config';

// Development only: the dev server stands in for Pangolin. It forwards /api (HTTP and the
// WebSocket) to the hub's web listener and adds the identity headers Pangolin would add. The hub
// trusts them only from a trusted proxy address: start it with BLINK_HUB_TRUSTED_PROXIES=127.0.0.1/32.
//
//   BLINK_DEV_ROLE=viewer npm run dev     try the app as a viewer (default: admin)
//   BLINK_DEV_USER=kim                    user name sent as Remote-User (default: dev)
//   BLINK_DEV_HUB=http://127.0.0.1:8781   the hub's web listener
//
// None of this reaches the build: the production app is served by the hub behind Pangolin.
const hub = process.env.BLINK_DEV_HUB || 'http://127.0.0.1:8781';
const identity: Record<string, string> = {
  'Remote-User': process.env.BLINK_DEV_USER || 'dev',
  'Remote-Name': process.env.BLINK_DEV_NAME || 'Developer',
  'Remote-Role': process.env.BLINK_DEV_ROLE || 'admin',
};

function addIdentity(req: ClientRequest) {
  for (const [name, value] of Object.entries(identity)) req.setHeader(name, value);
}

const apiProxy = {
  '/api': {
    target: hub,
    ws: true,
    changeOrigin: false,
    configure(proxy: { on(event: string, fn: (req: ClientRequest) => void): void }) {
      proxy.on('proxyReq', addIdentity);
      proxy.on('proxyReqWs', addIdentity);
    },
  },
};

// The service worker (src/sw/sw.ts) is built after the app, as one classic script at dist/sw.js (the site root, so
// it controls every page), with the list of built files to keep and a version made from their contents stamped in.
// A change to any built file is a new version, which the open app offers as "a new version is ready".
function serviceWorker(): Plugin {
  let outDir = '';
  let root = '';
  return {
    name: 'blink-sw',
    apply: 'build',
    configResolved(config) {
      root = config.root;
      outDir = resolve(config.root, config.build.outDir);
    },
    async closeBundle() {
      const files: string[] = [];
      const walk = (dir: string) => {
        for (const name of readdirSync(dir)) {
          const full = join(dir, name);
          if (statSync(full).isDirectory()) walk(full);
          else files.push(full);
        }
      };
      walk(outDir);
      const keep = files
        .map((f) => `/${relative(outDir, f).split(sep).join('/')}`)
        .filter((p) => p !== '/sw.js' && p !== '/index.html' && !p.endsWith('.map'))
        .sort();
      const hash = createHash('sha256');
      for (const p of [...keep, '/index.html']) hash.update(p).update(readFileSync(join(outDir, p)));
      const version = hash.digest('hex').slice(0, 12);
      await build({
        configFile: false,
        root,
        logLevel: 'warn',
        define: { __SW_VERSION__: JSON.stringify(version), __PRECACHE__: JSON.stringify(keep) },
        build: {
          outDir,
          emptyOutDir: false,
          copyPublicDir: false,
          sourcemap: false,
          lib: { entry: resolve(root, 'src/sw/sw.ts'), formats: ['iife'], name: 'blinkSw', fileName: () => 'sw.js' },
        },
      });
    },
  };
}

export default defineConfig({
  plugins: [react(), serviceWorker()],
  server: {
    host: '127.0.0.1',
    port: 5173,
    strictPort: true,
    proxy: apiProxy,
  },
  preview: {
    host: '127.0.0.1',
    port: 4173,
    strictPort: true,
    proxy: apiProxy,
  },
  build: {
    outDir: 'dist',
    emptyOutDir: true,
    sourcemap: false,
    chunkSizeWarningLimit: 600,
  },
  test: {
    environment: 'jsdom',
    include: ['src/**/*.test.{ts,tsx}'],
    setupFiles: ['src/test/setup.ts'],
    // The browser's zone must never leak into what the app shows: run the tests far from Brisbane.
    env: { TZ: 'America/New_York' },
    restoreMocks: true,
  },
});
