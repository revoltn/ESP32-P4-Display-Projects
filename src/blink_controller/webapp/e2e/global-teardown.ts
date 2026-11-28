// Stop the hub the global setup started (the whole process tree: uv and its Python child).

import { spawnSync } from 'node:child_process';
import { existsSync, readFileSync, rmSync } from 'node:fs';
import { STATE_FILE, type E2EState } from './hub';

export function stopHub(pid: number): void {
  if (!pid) return;
  if (process.platform === 'win32') {
    spawnSync('taskkill', ['/PID', String(pid), '/T', '/F'], { windowsHide: true });
  } else {
    try {
      process.kill(-pid, 'SIGTERM');
    } catch {
      // already gone
    }
  }
}

export default async function globalTeardown(): Promise<void> {
  if (!existsSync(STATE_FILE)) return;
  const s = JSON.parse(readFileSync(STATE_FILE, 'utf8')) as E2EState;
  stopHub(s.hubPid);
  rmSync(STATE_FILE, { force: true });
}
