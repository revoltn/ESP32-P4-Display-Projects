// Export to a USB drive (kents_plan_v02 3.3), pure parts and the folder writer. The dialog is
// components/ExportDialog.tsx; the hub plans the files (GET /export/plan) and streams the ZIP (GET /export.zip).

import type { ExportQuery } from '../api/endpoints';
import type { ExportFile, ExportPlan } from '../api/types';
import { bytes } from './format';
import type { Range } from './timeline';

/** Who may export. Mirrors the hub's export.EXPORT_ROLES (the hub enforces it; kents_plan_v02 2.2 and 3.3). */
export const EXPORT_ROLES: readonly string[] = ['family', 'admin'];

export function canExport(role: string): boolean {
  return EXPORT_ROLES.includes(role);
}

export interface ExportChoice {
  range: Range;
  cameras: string[];
  stills: boolean;
}

export function exportQuery(c: ExportChoice, meta = false): ExportQuery {
  const q: ExportQuery = { from: String(Math.floor(c.range.from)), to: String(Math.ceil(c.range.to)), camera: c.cameras };
  if (c.stills) q.stills = true;
  if (meta) q.meta = true;
  return q;
}

/** Why the export cannot start yet, in plain words; null when it can. */
export function blockedReason(c: ExportChoice, plan: ExportPlan | null, confirmed: boolean): string | null {
  if (c.cameras.length === 0) return 'Choose at least one camera.';
  if (!plan) return 'Counting the clips…';
  if (plan.clips === 0) return 'There are no clips in this range for these cameras.';
  if (plan.over_cap) return `This is ${bytes(plan.total_bytes)}, over the limit of ${bytes(plan.cap_bytes)} for one export. Choose a shorter range or fewer cameras.`;
  if (needsConfirm(plan) && !confirmed) return `This is ${bytes(plan.total_bytes)}. Tick the box to confirm there is room for it.`;
  return null;
}

export function needsConfirm(plan: Pick<ExportPlan, 'total_bytes' | 'confirm_bytes'>): boolean {
  return plan.total_bytes > plan.confirm_bytes;
}

/** "142 clips, 1.2 GB in all". */
export function planSummary(plan: ExportPlan): string {
  const clips = `${plan.clips.toLocaleString('en')} clip${plan.clips === 1 ? '' : 's'}`;
  return `${clips}, ${bytes(plan.total_bytes)} in all`;
}

/** The browser can write straight into a folder (File System Access API: Chrome and Edge on a computer). */
export function supportsFolder(w: unknown = typeof window === 'undefined' ? undefined : window): boolean {
  return !!w && typeof (w as { showDirectoryPicker?: unknown }).showDirectoryPicker === 'function';
}

// ---- the folder writer ---------------------------------------------------------------------------------

/** The parts of the File System Access API the writer uses (a test passes a fake). */
export interface WritableLike {
  write(data: BufferSource | Blob | string): Promise<void>;
  close(): Promise<void>;
  abort?(reason?: unknown): Promise<void>;
}
export interface FileHandleLike {
  getFile(): Promise<{ size: number }>;
  createWritable(): Promise<WritableLike>;
}
export interface DirHandleLike {
  getDirectoryHandle(name: string, options?: { create?: boolean }): Promise<DirHandleLike>;
  getFileHandle(name: string, options?: { create?: boolean }): Promise<FileHandleLike>;
}

export interface Progress {
  /** Files dealt with (written or skipped). */
  done: number;
  total: number;
  /** Bytes dealt with, including skipped files. */
  bytes: number;
  totalBytes: number;
  written: number;
  skipped: number;
  current: string | null;
}

export interface FolderResult extends Progress {
  failed: string[];
  cancelled: boolean;
}

export interface WriteOptions {
  fetchFile?: (url: string, init: RequestInit) => Promise<Response>;
  onProgress?: (p: Progress) => void;
  signal?: AbortSignal;
}

function aborted(signal?: AbortSignal): boolean {
  return !!signal && signal.aborted;
}

/**
 * Write an export into a folder: each file at its path (folders made as needed), a file already there with the same
 * size skipped (so running it again resumes), clips and pictures fetched one at a time and written as they arrive
 * (nothing whole in memory), export.csv and index.html from the plan's `meta`. Stops between files, and inside a
 * file, when `signal` aborts; a half-written file is discarded by the browser.
 */
export async function writeToFolder(plan: ExportPlan, dir: DirHandleLike, opts: WriteOptions = {}): Promise<FolderResult> {
  const fetchFile = opts.fetchFile ?? ((url, init) => fetch(url, init));
  const files: ExportFile[] = plan.files;
  const p: FolderResult = { done: 0, total: files.length, bytes: 0, totalBytes: plan.total_bytes, written: 0, skipped: 0, current: null, failed: [], cancelled: false };
  const report = () => opts.onProgress?.({ ...p });
  const dirs = new Map<string, DirHandleLike>([['', dir]]);
  const folder = async (path: string): Promise<DirHandleLike> => {
    const known = dirs.get(path);
    if (known) return known;
    const cut = path.lastIndexOf('/');
    const parent = await folder(cut < 0 ? '' : path.slice(0, cut));
    const made = await parent.getDirectoryHandle(cut < 0 ? path : path.slice(cut + 1), { create: true });
    dirs.set(path, made);
    return made;
  };
  for (const f of files) {
    if (aborted(opts.signal)) {
      p.cancelled = true;
      break;
    }
    p.current = f.path;
    report();
    const cut = f.path.lastIndexOf('/');
    const d = await folder(cut < 0 ? '' : f.path.slice(0, cut));
    const name = cut < 0 ? f.path : f.path.slice(cut + 1);
    let existing: number | null = null;
    try {
      existing = (await (await d.getFileHandle(name)).getFile()).size;
    } catch {
      existing = null; // not there yet
    }
    // export.csv and index.html are always written fresh; a clip or picture of the same size is the same file.
    if (f.kind !== 'meta' && existing === f.size) {
      p.skipped++;
      p.done++;
      p.bytes += f.size;
      continue;
    }
    const before = p.bytes;
    try {
      const handle = await d.getFileHandle(name, { create: true });
      if (f.kind === 'meta') {
        const text = plan.meta?.[f.path];
        if (text === undefined) throw new Error('missing meta');
        const w = await handle.createWritable();
        await w.write(new TextEncoder().encode(text));
        await w.close();
        p.bytes += f.size;
      } else {
        const res = await fetchFile(f.url ?? '', { credentials: 'same-origin', signal: opts.signal });
        if (!res.ok) throw new Error(`HTTP ${res.status}`);
        const w = await handle.createWritable();
        try {
          if (res.body) {
            const reader = res.body.getReader();
            for (;;) {
              if (aborted(opts.signal)) throw new DOMException('cancelled', 'AbortError');
              const { done, value } = await reader.read();
              if (done) break;
              await w.write(value);
              p.bytes += value.byteLength;
              report();
            }
          } else {
            const buf = await res.arrayBuffer();
            await w.write(buf);
            p.bytes += buf.byteLength;
          }
          await w.close();
        } catch (err) {
          await w.abort?.(err).catch(() => undefined);
          throw err;
        }
      }
      p.written++;
    } catch (err) {
      p.bytes = before;
      if (aborted(opts.signal) || (err instanceof DOMException && err.name === 'AbortError')) {
        p.cancelled = true;
        break;
      }
      p.failed.push(f.path);
    }
    p.done++;
  }
  p.current = null;
  report();
  return p;
}
