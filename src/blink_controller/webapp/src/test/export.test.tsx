import { fireEvent, screen, waitFor, within } from '@testing-library/react';
import { afterEach, describe, expect, it, vi } from 'vitest';
import type { ExportPlan } from '../api/types';
import { FakeDir } from './fakeDir';
import { camera, me } from './fixtures';
import { FakeHub, renderApp } from './harness';

const GB = 1024 ** 3;

function plan(more: Partial<ExportPlan> = {}): ExportPlan {
  return {
    since: 0, until: 1, timezone: 'Australia/Brisbane', cameras: ['front', 'side'], stills: false, clips: 2, presses: 1, missing: 0,
    clip_bytes: 30, total_bytes: 3 * 1024 * 1024, cap_bytes: 50 * GB, confirm_bytes: 5 * GB, over_cap: false,
    files: [
      { path: 'front/2026-11-28/07-02-03_person.mp4', kind: 'clip', size: 10, sha256: 'a', event: 'e1', camera: 'front', url: '/api/v1/events/e1/clip' },
      { path: 'export.csv', kind: 'meta', size: 6, sha256: null, event: null, camera: null, url: null },
    ],
    meta: null,
    ...more,
  };
}

function setup(answer: ExportPlan = plan()) {
  return new FakeHub()
    .on('GET /api/v1/cameras', { cameras: [camera('front', 'Front', { order: 1 }), camera('side', 'Side', { order: 2 }), camera('back', 'Back', { order: 3 })], blink: 'not_configured' })
    .on('GET /api/v1/timeline', { since: 0, until: 1, now: 1, timezone: 'Australia/Brisbane', cap: 5000, truncated: false, counts: {}, events: [] })
    .on('GET /api/v1/export/plan', (call) => (call.url.includes('meta=true') ? { ...answer, meta: { 'export.csv': 'a,b\r\n' } } : answer))
    .on('POST /api/v1/export/log', { status: 204 });
}

afterEach(() => {
  vi.unstubAllGlobals();
  delete (window as unknown as { showDirectoryPicker?: unknown }).showDirectoryPicker;
});

describe('the export dialog', () => {
  it('is for admins only', async () => {
    renderApp('/timeline', setup(), me('viewer'));
    await screen.findByTestId('tl-range-text');
    await waitFor(() => expect(document.querySelectorAll('.tl-track')).toHaveLength(3));
    expect(screen.queryByTestId('tl-export')).toBeNull();
  });

  it('starts from the range and shown cameras, shows the count and size, and offers the ZIP', async () => {
    const hub = setup();
    renderApp('/timeline?from=2026-11-28T06:00&to=2026-11-28T12:00&hide=back', hub, me('admin'));
    fireEvent.click(await screen.findByTestId('tl-export'));
    const dialog = await screen.findByTestId('export-dialog');
    await waitFor(() => expect(within(dialog).getByTestId('export-summary')).toHaveTextContent('2 clips, 3.00 MB in all · 1 doorbell press listed in export.csv'));
    const q = new URLSearchParams(hub.callsTo('GET', '/api/v1/export/plan')[0]!.url.split('?')[1]);
    expect(q.getAll('camera')).toEqual(['front', 'side']);
    expect(q.get('from')).toBe(String(Date.parse('2026-11-27T20:00:00Z') / 1000));
    expect(within(dialog).getByRole('checkbox', { name: 'Back' })).not.toBeChecked();
    const zip = screen.getByTestId('export-zip');
    expect(zip.getAttribute('href')).toMatch(/^\/api\/v1\/export\.zip\?from=\d+&to=\d+&camera=front&camera=side$/);
    expect(zip).toHaveAttribute('download');
    // This test browser has no folder picker: it says the export comes as a ZIP.
    expect(screen.queryByTestId('export-folder')).toBeNull();
    expect(within(dialog).getByText(/cannot write into a folder/)).toBeInTheDocument();

    // Adding a camera and stills asks again.
    fireEvent.click(within(dialog).getByRole('checkbox', { name: 'Back' }));
    fireEvent.click(within(dialog).getByRole('checkbox', { name: /best still/ }));
    await waitFor(() => {
      const last = new URLSearchParams(hub.callsTo('GET', '/api/v1/export/plan').at(-1)!.url.split('?')[1]);
      expect(last.getAll('camera')).toEqual(['front', 'side', 'back']);
      expect(last.get('stills')).toBe('true');
    });
  });

  it('asks before more than 5 GB and refuses over the cap', async () => {
    renderApp('/timeline', setup(plan({ total_bytes: 7 * GB })), me('admin'));
    fireEvent.click(await screen.findByTestId('tl-export'));
    const box = await screen.findByTestId('export-confirm');
    expect(screen.getByTestId('export-zip')).toHaveAttribute('aria-disabled', 'true');
    expect(screen.getByTestId('export-zip')).not.toHaveAttribute('href');
    fireEvent.click(box);
    await waitFor(() => expect(screen.getByTestId('export-zip')).toHaveAttribute('href'));
  });

  it('over the cap: says so and cannot start', async () => {
    renderApp('/timeline', setup(plan({ total_bytes: 60 * GB, over_cap: true })), me('admin'));
    fireEvent.click(await screen.findByTestId('tl-export'));
    expect(await screen.findByText(/over the limit of 50\.0 GB/)).toBeInTheDocument();
    expect(screen.getByTestId('export-zip')).toHaveAttribute('aria-disabled', 'true');
  });

  it('saves into a folder with progress, then tells the hub', async () => {
    const dir = new FakeDir();
    (window as unknown as { showDirectoryPicker: () => Promise<FakeDir> }).showDirectoryPicker = async () => dir;
    vi.stubGlobal('fetch', async () => new Response(new Uint8Array(10).fill(7)));
    const hub = setup();
    renderApp('/timeline', hub, me('admin'));
    fireEvent.click(await screen.findByTestId('tl-export'));
    await waitFor(() => expect(screen.getByTestId('export-folder')).toBeEnabled());
    fireEvent.click(screen.getByTestId('export-folder'));
    expect(await screen.findByText(/Done\. 2 written, 0 already there/)).toBeInTheDocument();
    expect(dir.file('front/2026-11-28/07-02-03_person.mp4')).toEqual(new Uint8Array(10).fill(7));
    expect(new TextDecoder().decode(dir.file('export.csv'))).toBe('a,b\r\n');
    await waitFor(() => expect(hub.callsTo('POST', '/api/v1/export/log')).toHaveLength(1));
    expect(hub.callsTo('POST', '/api/v1/export/log')[0]!.body).toMatchObject({ files: 2, written: 2, finished: true, cameras: ['front', 'side'] });
  });
});
