// System page, Activity (admins): the hub's audit log (GET /audit). Sign-ins, role changes and every change made
// through the web API, newest first, with filters and "older" paging. Rows older than keep_days are pruned by the hub.

import { useEffect, useState } from 'react';
import { api } from '../api/endpoints';
import type { AuditPage, AuditRow } from '../api/types';
import { formatTs } from '../lib/time';
import { ErrorNotice, Loading } from './ui';

const ACTIONS: Record<string, string> = {
  sign_in: 'Signed in',
  role_changed: 'Role changed',
  event_patch: 'Reviewed or pinned an event',
  event_delete: 'Deleted an event',
  events_mark_all_reviewed: 'Marked all reviewed',
  config_patch: 'Changed settings',
  config_rollback: 'Restored settings',
  secret_put: 'Stored a secret',
  secret_delete: 'Deleted a secret',
  alerts_snooze: 'Snoozed alerts',
  alerts_unsnooze: 'Ended a snooze',
  alerts_target_test: 'Sent a test alert',
  camera_refresh: 'Asked for a snapshot',
  export_zip: 'Exported a ZIP',
  export_log: 'Exported to a folder',
  live_start: 'Opened live view',
  live_stop: 'Closed live view',
  talk_start: 'Talked through a camera',
  device_add: 'Added a display',
  device_rotate: 'New key for a display',
  device_delete: 'Removed a display',
  device_cmd: 'Sent a display command',
  retention_sweep: 'Ran the clean-up',
};

/** "Deleted an event", or the action's own name for one this page does not know. */
export function actionText(action: string): string {
  return ACTIONS[action] ?? action.replace(/_/g, ' ');
}

/** What the row's detail adds, short: the refusal, pin or review, the settings sections. */
export function detailText(row: AuditRow): string {
  const d = row.detail as Record<string, unknown>;
  const parts: string[] = [];
  if (typeof d.refused === 'string') parts.push(`refused (${d.refused.replace('_', ' ')})`);
  if (Array.isArray(d.sections)) parts.push(d.sections.join(', '));
  if (typeof d.pinned === 'boolean') parts.push(d.pinned ? 'pinned' : 'unpinned');
  if (typeof d.reviewed === 'boolean') parts.push(d.reviewed ? 'reviewed' : 'marked new');
  if (typeof d.op === 'string') parts.push(d.op);
  if (typeof d.from === 'string' && row.action === 'role_changed') parts.push(`was ${d.from}`);
  if (d.via === 'break_glass') parts.push('break-glass');
  return parts.join('; ');
}

function statusOf(row: AuditRow): number | null {
  const s = (row.detail as Record<string, unknown>).status;
  return typeof s === 'number' ? s : null;
}

export function ActivityLog({ timeZone }: { timeZone: string }) {
  const [filters, setFilters] = useState<{ user: string; action: string }>({ user: '', action: '' });
  const [page, setPage] = useState<AuditPage | null>(null);
  const [rows, setRows] = useState<AuditRow[]>([]);
  const [error, setError] = useState<unknown>(null);
  const [busy, setBusy] = useState(false);

  const load = async (before?: number) => {
    setBusy(true);
    try {
      const next = await api.audit({
        limit: 50,
        ...(filters.user ? { user: filters.user } : {}),
        ...(filters.action ? { action: filters.action } : {}),
        ...(before ? { before } : {}),
      });
      setPage(next);
      setRows((prev) => (before ? [...prev, ...next.rows] : next.rows));
      setError(null);
    } catch (err) {
      setError(err);
    } finally {
      setBusy(false);
    }
  };

  useEffect(() => {
    void load();
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [filters.user, filters.action]);

  return (
    <section className="card activity" data-testid="activity">
      <div className="card-head">
        <h2>Activity</h2>
        {page && <span className="muted small">kept {page.keep_days} days</span>}
      </div>
      <div className="activity-filters">
        <label>
          Who{' '}
          <select value={filters.user} onChange={(e) => setFilters((f) => ({ ...f, user: e.target.value }))} aria-label="Who">
            <option value="">Everyone</option>
            {(page?.users ?? []).map((u) => (
              <option key={u} value={u}>
                {u}
              </option>
            ))}
          </select>
        </label>
        <label>
          What{' '}
          <select value={filters.action} onChange={(e) => setFilters((f) => ({ ...f, action: e.target.value }))} aria-label="What">
            <option value="">Everything</option>
            {(page?.actions ?? []).map((a) => (
              <option key={a} value={a}>
                {actionText(a)}
              </option>
            ))}
          </select>
        </label>
      </div>
      {error ? <ErrorNotice error={error} retry={() => void load()} what="the activity" /> : null}
      {!page && !error ? (
        <Loading />
      ) : rows.length === 0 ? (
        <p className="muted">Nothing recorded yet.</p>
      ) : (
        <div className="table-wrap">
          <table className="activity-table">
            <thead>
              <tr>
                <th scope="col">When</th>
                <th scope="col">Who</th>
                <th scope="col">What</th>
                <th scope="col">On</th>
                <th scope="col">Result</th>
              </tr>
            </thead>
            <tbody>
              {rows.map((r) => {
                const status = statusOf(r);
                const failed = status !== null && status >= 400;
                return (
                  <tr key={r.id} className={failed ? 'is-refused' : undefined}>
                    <td className="nowrap">{formatTs(r.ts, timeZone)}</td>
                    <td title={`${r.user}${r.ip ? ` from ${r.ip}` : ''}`}>
                      {r.name ?? r.user} {r.role && <span className={`role role-${r.role}`}>{r.role}</span>}
                    </td>
                    <td>
                      {actionText(r.action)}
                      {detailText(r) && <span className="muted small"> · {detailText(r)}</span>}
                    </td>
                    <td className="muted small">{r.target ?? ''}</td>
                    <td className="small">{status === null ? '' : status === 401 || status === 403 ? `refused ${status}` : failed ? `failed ${status}` : 'ok'}</td>
                  </tr>
                );
              })}
            </tbody>
          </table>
        </div>
      )}
      {page?.next && (
        <p>
          <button type="button" className="btn btn-small" onClick={() => void load(page.next ?? undefined)} disabled={busy}>
            {busy ? 'Loading…' : 'Older'}
          </button>
        </p>
      )}
    </section>
  );
}
