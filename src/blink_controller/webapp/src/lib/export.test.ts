import { describe, expect, it } from 'vitest';
import type { ExportPlan } from '../api/types';
import { FakeDir } from '../test/fakeDir';
import { blockedReason, canExport, exportQuery, needsConfirm, planSummary, supportsFolder, writeToFolder, type Progress } from './export';

const GB = 1024 ** 3;

function plan(more: Partial<ExportPlan> = {}): ExportPlan {
  return {
    since: 1000,
    until: 5000,
    timezone: 'Australia/Brisbane',
    cameras: ['front', 'side'],
    stills: false,
    clips: 2,
    presses: 1,
    missing: 0,
    clip_bytes: 30,
    total_bytes: 30 + 4 + 12 + 9,
    cap_bytes: 50 * GB,
    confirm_bytes: 5 * GB,
    over_cap: false,
    files: [
      { path: 'front/2026-11-28/07-02-03_person.mp4', kind: 'clip', size: 10, sha256: 'a', event: 'e1', camera: 'front', url: '/api/v1/events/e1/clip' },
      { path: 'front/2026-11-28/07-02-03_person.webp', kind: 'thumb', size: 4, sha256: null, event: 'e1', camera: 'front', url: '/api/v1/events/e1/thumb' },
      { path: 'side/2026-11-28/08-00-00_vehicle.mp4', kind: 'clip', size: 20, sha256: 'b', event: 'e3', camera: 'side', url: '/api/v1/events/e3/clip' },
      { path: 'export.csv', kind: 'meta', size: 12, sha256: null, event: null, camera: null, url: null },
      { path: 'index.html', kind: 'meta', size: 9, sha256: null, event: null, camera: null, url: null },
    ],
    meta: { 'export.csv': '﻿camera,x\n', 'index.html': '<!doctype' },
    ...more,
  };
}

const bodies: Record<string, Uint8Array<ArrayBuffer>> = {
  '/api/v1/events/e1/clip': new Uint8Array(10).fill(1),
  '/api/v1/events/e1/thumb': new Uint8Array(4).fill(2),
  '/api/v1/events/e3/clip': new Uint8Array(20).fill(3),
};

function fakeFetch(fail: string[] = []) {
  const calls: string[] = [];
  const fn = async (url: string) => {
    calls.push(url);
    if (fail.includes(url)) return new Response('nope', { status: 404 });
    return new Response(bodies[url]!);
  };
  return { fn, calls };
}

describe('export choices', () => {
  it('only admins export, for now (one place to widen it)', () => {
    expect(canExport('admin')).toBe(true);
    expect(canExport('viewer')).toBe(false);
  });

  it('builds the hub query', () => {
    expect(exportQuery({ range: { from: 1000.4, to: 5000.2 }, cameras: ['front'], stills: false })).toEqual({ from: '1000', to: '5001', camera: ['front'] });
    expect(exportQuery({ range: { from: 1, to: 2 }, cameras: [], stills: true }, true)).toEqual({ from: '1', to: '2', camera: [], stills: true, meta: true });
  });

  it('says why it cannot start: no camera, nothing, over the cap, needs a confirmation', () => {
    const c = { range: { from: 0, to: 1 }, cameras: ['front'], stills: false };
    expect(blockedReason({ ...c, cameras: [] }, plan(), false)).toBe('Choose at least one camera.');
    expect(blockedReason(c, null, false)).toBe('Counting the clips…');
    expect(blockedReason(c, plan({ clips: 0 }), false)).toMatch(/no clips/);
    expect(blockedReason(c, plan({ over_cap: true, total_bytes: 60 * GB }), true)).toMatch(/over the limit of 50\.0 GB/);
    const big = plan({ total_bytes: 6 * GB });
    expect(needsConfirm(big)).toBe(true);
    expect(blockedReason(c, big, false)).toMatch(/Tick the box/);
    expect(blockedReason(c, big, true)).toBeNull();
    expect(blockedReason(c, plan(), false)).toBeNull();
    expect(planSummary(plan())).toBe('2 clips, 55 B in all');
  });

  it('knows when the browser can write into a folder', () => {
    expect(supportsFolder({ showDirectoryPicker: () => undefined })).toBe(true);
    expect(supportsFolder({})).toBe(false);
    expect(supportsFolder(undefined)).toBe(false);
  });
});

describe('the folder writer', () => {
  it('writes every file at its path, the csv and page from the plan, with progress', async () => {
    const dir = new FakeDir();
    const { fn, calls } = fakeFetch();
    const seen: Progress[] = [];
    const result = await writeToFolder(plan(), dir, { fetchFile: fn, onProgress: (p) => seen.push(p) });
    expect(result).toMatchObject({ done: 5, total: 5, written: 5, skipped: 0, failed: [], cancelled: false, bytes: 55 });
    expect(dir.file('front/2026-11-28/07-02-03_person.mp4')).toEqual(bodies['/api/v1/events/e1/clip']);
    expect(dir.file('side/2026-11-28/08-00-00_vehicle.mp4')!.length).toBe(20);
    expect(new TextDecoder('utf-8', { ignoreBOM: true }).decode(dir.file('export.csv'))).toBe('﻿camera,x\n');
    expect(dir.file('export.csv')!.length).toBe(12); // the size the hub announced, mark included
    expect(calls).toEqual(['/api/v1/events/e1/clip', '/api/v1/events/e1/thumb', '/api/v1/events/e3/clip']);
    const sizes = seen.map((p) => p.bytes);
    expect(sizes).toEqual([...sizes].sort((a, b) => a - b));
    expect(seen.at(-1)!.current).toBeNull();
  });

  it('skips files already there with the same size, so running it again resumes; rewrites the rest', async () => {
    const dir = new FakeDir();
    await writeToFolder(plan(), dir, { fetchFile: fakeFetch().fn });
    // A half-written clip from a stopped run has another size.
    const side = await (await dir.getDirectoryHandle('side')).getDirectoryHandle('2026-11-28');
    side.files.set('08-00-00_vehicle.mp4', new Uint8Array(7));
    const { fn, calls } = fakeFetch();
    const again = await writeToFolder(plan(), dir, { fetchFile: fn });
    expect(again).toMatchObject({ written: 3, skipped: 2, bytes: 55 }); // the clip of the wrong size and the two meta files
    expect(calls).toEqual(['/api/v1/events/e3/clip']);
    expect(dir.file('side/2026-11-28/08-00-00_vehicle.mp4')!.length).toBe(20);
  });

  it('counts a file the hub refuses as failed and goes on', async () => {
    const dir = new FakeDir();
    const result = await writeToFolder(plan(), dir, { fetchFile: fakeFetch(['/api/v1/events/e1/clip']).fn });
    expect(result.failed).toEqual(['front/2026-11-28/07-02-03_person.mp4']);
    expect(result.written).toBe(4);
    expect(dir.file('front/2026-11-28/07-02-03_person.mp4')!.length).toBe(0); // nothing half-written kept
  });

  it('stops when cancelled', async () => {
    const dir = new FakeDir();
    const ctrl = new AbortController();
    const result = await writeToFolder(plan(), dir, {
      fetchFile: fakeFetch().fn,
      signal: ctrl.signal,
      onProgress: (p) => {
        if (p.written === 1) ctrl.abort();
      },
    });
    expect(result.cancelled).toBe(true);
    expect(result.written).toBeLessThan(5);
    expect(dir.file('index.html')).toBeUndefined();
  });
});
