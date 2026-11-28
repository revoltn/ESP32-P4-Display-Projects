import react from '@vitejs/plugin-react';
import type { ClientRequest } from 'node:http';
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

export default defineConfig({
  plugins: [react()],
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
