// Export to a USB drive (kents_plan_v02 3.3): opened from the Timeline with its range and shown cameras. The person
// adjusts them, chooses stills, sees the count and size, and then either saves straight into a folder (Chrome and
// Edge on a computer: the File System Access API, progress, cancel, files already there skipped) or downloads one ZIP
// that the hub streams (every other browser, phones included).

import { useEffect, useRef, useState } from 'react';
import { api, describeError } from '../api/endpoints';
import type { ExportPlan } from '../api/types';
import { blockedReason, exportQuery, needsConfirm, planSummary, supportsFolder, writeToFolder, type DirHandleLike, type FolderResult, type Progress } from '../lib/export';
import { bytes } from '../lib/format';
import { parseWall, rangeText, wallText, MAX_SPAN_S, type Range } from '../lib/timeline';
import { Dialog, Meter, Notice } from './ui';

export interface ExportDialogProps {
  open: boolean;
  onClose: () => void;
  range: Range;
  /** The cameras that have rows, in order; `shown` are the ones not hidden on the Timeline. */
  cameras: { id: string; name: string }[];
  shown: string[];
  timeZone: string;
}

type Run = { state: 'idle' } | { state: 'writing'; progress: Progress } | { state: 'done'; result: FolderResult } | { state: 'zip' } | { state: 'error'; text: string };

export function ExportDialog({ open, onClose, range, cameras, shown, timeZone }: ExportDialogProps) {
  const [from, setFrom] = useState(range.from);
  const [to, setTo] = useState(range.to);
  const [picked, setPicked] = useState<string[]>(shown);
  const [stills, setStills] = useState(false);
  const [confirmed, setConfirmed] = useState(false);
  const [plan, setPlan] = useState<ExportPlan | null>(null);
  const [planError, setPlanError] = useState<unknown>(null);
  const [run, setRun] = useState<Run>({ state: 'idle' });
  const stop = useRef<AbortController | null>(null);

  // Every time it opens it starts from the Timeline's range and cameras.
  useEffect(() => {
    if (!open) return;
    setFrom(range.from);
    setTo(range.to);
    setPicked(shown);
    setConfirmed(false);
    setRun({ state: 'idle' });
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [open]);

  const choice = { range: { from, to }, cameras: picked, stills };
  const key = JSON.stringify(exportQuery(choice));
  useEffect(() => {
    if (!open) return;
    setPlan(null);
    setPlanError(null);
    if (picked.length === 0) return;
    const ctrl = new AbortController();
    const timer = window.setTimeout(() => {
      api.exportPlan(exportQuery(choice), ctrl.signal).then(
        (p) => setPlan(p),
        (err: unknown) => {
          if (!ctrl.signal.aborted) setPlanError(err);
        },
      );
    }, 250);
    return () => {
      window.clearTimeout(timer);
      ctrl.abort();
    };
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [open, key]);
  useEffect(() => () => stop.current?.abort(), []);

  const blocked = planError ? describeError(planError) : blockedReason(choice, plan, confirmed);
  const busy = run.state === 'writing';
  const folderOk = supportsFolder();

  const toFolder = async () => {
    let dir: DirHandleLike;
    try {
      const picker = (window as unknown as { showDirectoryPicker: (o: object) => Promise<DirHandleLike> }).showDirectoryPicker;
      dir = await picker({ mode: 'readwrite', id: 'blink-export' });
    } catch {
      return; // the person closed the folder picker
    }
    const ctrl = new AbortController();
    stop.current = ctrl;
    try {
      const full = await api.exportPlan(exportQuery(choice, true), ctrl.signal);
      setRun({ state: 'writing', progress: { done: 0, total: full.files.length, bytes: 0, totalBytes: full.total_bytes, written: 0, skipped: 0, current: null } });
      const result = await writeToFolder(full, dir, { signal: ctrl.signal, onProgress: (progress) => setRun({ state: 'writing', progress }) });
      setRun({ state: 'done', result });
      api
        .exportLog({ since: full.since, until: full.until, cameras: full.cameras, files: full.files.length, bytes: full.total_bytes, written: result.written, finished: !result.cancelled && result.failed.length === 0 })
        .catch(() => undefined);
    } catch (err) {
      setRun(ctrl.signal.aborted ? { state: 'idle' } : { state: 'error', text: describeError(err) });
    } finally {
      stop.current = null;
    }
  };

  const setRange = (which: 'from' | 'to', value: string) => {
    const t = parseWall(value, timeZone);
    if (t === null) return;
    if (which === 'from') {
      setFrom(t);
      if (to <= t || to - t > MAX_SPAN_S) setTo(Math.min(t + MAX_SPAN_S, Math.max(to, t + 300)));
    } else {
      setTo(t);
      if (t <= from || t - from > MAX_SPAN_S) setFrom(Math.max(t - MAX_SPAN_S, Math.min(from, t - 300)));
    }
  };

  const zipHref = api.exportZipUrl(exportQuery(choice));
  const progress = run.state === 'writing' ? run.progress : null;

  return (
    <Dialog
      open={open}
      title="Export to a USB drive"
      onClose={() => {
        if (!busy) onClose();
      }}
      dismissable={!busy}
      actions={
        busy ? (
          <button type="button" className="btn" onClick={() => stop.current?.abort()} data-testid="export-cancel">
            Cancel
          </button>
        ) : (
          <>
            <button type="button" className="btn" onClick={onClose}>
              Close
            </button>
            <a
              className={`btn${folderOk ? '' : ' btn-primary'}`}
              href={blocked ? undefined : zipHref}
              aria-disabled={blocked ? true : undefined}
              download
              onClick={(e) => {
                if (blocked) e.preventDefault();
                else setRun({ state: 'zip' });
              }}
              data-testid="export-zip"
            >
              Download ZIP
            </a>
            {folderOk && (
              <button type="button" className="btn btn-primary" disabled={!!blocked} onClick={() => void toFolder()} data-testid="export-folder">
                Save to a folder…
              </button>
            )}
          </>
        )
      }
    >
      <div className="export-form" data-testid="export-dialog">
        <div className="tl-range-inputs">
          <label>
            From
            <input type="datetime-local" step={60} value={wallText(from, timeZone).slice(0, 16)} onChange={(e) => setRange('from', e.target.value)} disabled={busy} data-testid="export-from" />
          </label>
          <label>
            To
            <input type="datetime-local" step={60} value={wallText(to, timeZone).slice(0, 16)} onChange={(e) => setRange('to', e.target.value)} disabled={busy} data-testid="export-to" />
          </label>
        </div>
        <p className="muted small">{rangeText({ from, to }, timeZone)} ({timeZone})</p>
        <fieldset className="export-cameras" disabled={busy}>
          <legend>Cameras</legend>
          {cameras.map((c) => (
            <label key={c.id} className="check">
              <input
                type="checkbox"
                checked={picked.includes(c.id)}
                onChange={(e) => setPicked((p) => (e.target.checked ? cameras.map((x) => x.id).filter((id) => id === c.id || p.includes(id)) : p.filter((id) => id !== c.id)))}
              />
              {c.name}
            </label>
          ))}
        </fieldset>
        <label className="check">
          <input type="checkbox" checked={stills} onChange={(e) => setStills(e.target.checked)} disabled={busy} />
          Also the best still of each clip (.jpg)
        </label>
        <p className="muted small">
          Always included: a thumbnail beside each clip, <code>export.csv</code> (camera, time, length, what was seen, alert, file, SHA-256) and{' '}
          <code>index.html</code>, a page that lists and plays the clips from the drive without the hub. Files go in one folder per camera and day.
        </p>
        <div className="export-summary" data-testid="export-summary" aria-live="polite">
          {plan ? (
            <>
              <strong>{planSummary(plan)}</strong>
              {plan.presses > 0 && <span className="muted"> · {plan.presses} doorbell press{plan.presses === 1 ? '' : 'es'} listed in export.csv</span>}
              {plan.missing > 0 && <span className="muted"> · {plan.missing} clip{plan.missing === 1 ? ' is' : 's are'} no longer on the share</span>}
            </>
          ) : picked.length ? (
            <span className="muted">Counting…</span>
          ) : null}
        </div>
        {plan && needsConfirm(plan) && !plan.over_cap && (
          <label className="check export-confirm">
            <input type="checkbox" checked={confirmed} onChange={(e) => setConfirmed(e.target.checked)} data-testid="export-confirm" />
            This export is {bytes(plan.total_bytes)}. The drive has room for it.
          </label>
        )}
        {blocked && plan !== null && <Notice kind={plan.over_cap ? 'error' : 'info'}>{blocked}</Notice>}
        {planError ? <Notice kind="error">{describeError(planError)}</Notice> : null}
        {!folderOk && <p className="muted small">This browser cannot write into a folder, so the export comes as one ZIP download. Unzip it onto the drive.</p>}
        {progress && (
          <div className="export-progress" data-testid="export-progress">
            <Meter value={progress.totalBytes ? (progress.bytes / progress.totalBytes) * 100 : 0} label="Export progress" warnAt={101} />
            <p className="small">
              {progress.done} of {progress.total} files, {bytes(progress.bytes)} of {bytes(progress.totalBytes)}
              {progress.skipped ? ` · ${progress.skipped} already there` : ''}
              {progress.current ? <span className="muted"> · {progress.current}</span> : null}
            </p>
          </div>
        )}
        {run.state === 'done' && (
          <Notice kind={run.result.failed.length || run.result.cancelled ? 'warn' : 'ok'}>
            {run.result.cancelled ? 'Stopped. ' : 'Done. '}
            {run.result.written} written, {run.result.skipped} already there
            {run.result.failed.length ? `, ${run.result.failed.length} failed (${run.result.failed.slice(0, 3).join(', ')})` : ''}.
            {run.result.cancelled ? ' Start it again to carry on: files already written are skipped.' : ''}
          </Notice>
        )}
        {run.state === 'zip' && <Notice kind="ok">The download has started; the browser shows its progress. Unzip it onto the drive.</Notice>}
        {run.state === 'error' && <Notice kind="error">{run.text}</Notice>}
      </div>
    </Dialog>
  );
}
