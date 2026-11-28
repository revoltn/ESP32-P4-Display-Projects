// Writes that may be taken offline: sent at once when the hub answers, kept in the outbox when it cannot be
// reached. The page shows the result at once either way (an event marked reviewed stays marked), with a
// "waiting to send" mark while the outbox holds anything.

import { request } from '../../api/client';
import type { HubEvent, MarkAllResult, Snooze } from '../../api/types';
import { enqueue, replay, type OutboxAction, type ReplayResult } from './outbox';
import { isUnreachable } from './reads';
import { offlineStatus } from './status';

/** How the hub is told about one kept action (also the replay's sender). */
export async function sendAction(action: OutboxAction): Promise<void> {
  switch (action.kind) {
    case 'review':
      await request('patch', '/api/v1/events/{event_id}', { path: { event_id: action.event }, body: { reviewed: action.reviewed } });
      return;
    case 'mark_all':
      await request('post', '/api/v1/events/mark-all-reviewed', { body: { before: action.before } });
      return;
    case 'snooze':
      await request('post', '/api/v1/alerts/snooze', { body: { scope: action.scope, until: action.until } });
      return;
  }
}

export function replayOutbox(): Promise<ReplayResult> {
  return replay(sendAction);
}

/** Mark an event reviewed (or new again) for `user`. Offline: kept, and the event comes back as it will be. */
export async function setReviewed(ev: HubEvent, reviewed: boolean, user: string): Promise<{ event: HubEvent; queued: boolean }> {
  try {
    const res = await request('patch', '/api/v1/events/{event_id}', { path: { event_id: ev.id }, body: { reviewed } });
    return { event: res.data as unknown as HubEvent, queued: false };
  } catch (err) {
    if (!isUnreachable(err)) throw err;
    offlineStatus.unreachable();
    const kept = await enqueue({ kind: 'review', event: ev.id, reviewed }, reviewed ? 'Mark reviewed' : 'Mark as new');
    if (!kept) throw err;
    const others = ev.reviewed_by.filter((u) => u !== user);
    return { event: { ...ev, reviewed_by: reviewed ? [...others, user] : others }, queued: true };
  }
}

/** Everything up to now counts as read. Online the hub's clock decides "now"; kept offline, the moment it was pressed. */
export async function markAllReviewed(): Promise<{ result: MarkAllResult | null; queued: boolean }> {
  const before = Date.now() / 1000;
  try {
    const res = await request('post', '/api/v1/events/mark-all-reviewed', { body: null });
    return { result: res.data as unknown as MarkAllResult, queued: false };
  } catch (err) {
    if (!isUnreachable(err)) throw err;
    offlineStatus.unreachable();
    if (!(await enqueue({ kind: 'mark_all', before }, 'Mark all reviewed'))) throw err;
    return { result: null, queued: true };
  }
}

/** Snooze `scope` for `minutes` from now. Kept offline with its end time, so a late send ends when it would have. */
export async function snoozeFor(scope: string, minutes: number, label: string): Promise<{ snoozes: Snooze[] | null; queued: boolean }> {
  const until = Math.round(Date.now() / 1000 + minutes * 60);
  try {
    const res = await request('post', '/api/v1/alerts/snooze', { body: { scope, until } });
    return { snoozes: (res.data as unknown as { snoozes: Snooze[] }).snoozes, queued: false };
  } catch (err) {
    if (!isUnreachable(err)) throw err;
    offlineStatus.unreachable();
    if (!(await enqueue({ kind: 'snooze', scope, until }, label))) throw err;
    return { snoozes: null, queued: true };
  }
}
