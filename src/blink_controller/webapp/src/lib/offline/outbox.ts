// Actions taken while the hub cannot be reached (mark reviewed, mark all reviewed, snooze), kept in IndexedDB
// and sent in the order they were taken once it can be reached again.
//
// Replay is conflict-safe: every action is written so that sending it twice, or late, does no harm (reviewed
// = true/false, not a toggle; "mark all" carries its own time; a snooze carries the time it ends, not a
// length). A 4xx answer means the hub will never accept it (the event was deleted, the snooze has already
// ended, the role does not allow it): the action is dropped and the person told. No answer, a 5xx or 429:
// replay stops and tries again later, keeping the order. A sign-in that ran out stops replay too.

import { ApiError } from '../../api/client';
import { all, available, count, del, put, STORES } from './idb';
import { isSignIn, isUnreachable, signedOut } from './reads';
import { offlineStatus } from './status';
import { currentOwner } from './store';

export type OutboxAction =
  | { kind: 'review'; event: string; reviewed: boolean }
  | { kind: 'mark_all'; before: number }
  | { kind: 'snooze'; scope: string; until: number };

export interface OutboxItem {
  id?: number;
  user: string;
  /** Epoch ms when the person did it. */
  at: number;
  /** Plain words for the "waiting to send" list and for a refusal. */
  label: string;
  action: OutboxAction;
}

export type Sender = (action: OutboxAction) => Promise<void>;

export async function refreshCount(): Promise<number> {
  let n = 0;
  if (available()) {
    try {
      n = await count(STORES.outbox);
    } catch {
      n = 0;
    }
  }
  offlineStatus.setWaiting(n);
  return n;
}

/** Keep an action to send later. False when this device cannot keep it (no IndexedDB, nobody signed in). */
export async function enqueue(action: OutboxAction, label: string): Promise<boolean> {
  const user = await currentOwner();
  if (!available() || user === null) return false;
  try {
    await put<OutboxItem>(STORES.outbox, { user, at: Date.now(), label, action });
  } catch {
    return false;
  }
  await refreshCount();
  return true;
}

export async function pending(): Promise<OutboxItem[]> {
  if (!available()) return [];
  try {
    return (await all<OutboxItem>(STORES.outbox)).sort((a, b) => (a.id ?? 0) - (b.id ?? 0));
  } catch {
    return [];
  }
}

export interface ReplayResult {
  sent: number;
  dropped: number;
  /** Why replay stopped early: the hub is still out of reach, or a new sign-in is needed. */
  stopped: 'unreachable' | 'signin' | null;
}

let running: Promise<ReplayResult> | null = null;

/** Send what is waiting, oldest first. One replay at a time; a second call while one runs gets the same result. */
export function replay(send: Sender): Promise<ReplayResult> {
  if (!running) {
    running = replayOnce(send).finally(() => {
      running = null;
    });
  }
  return running;
}

function refusalText(item: OutboxItem, err: ApiError): string {
  const why =
    err.status === 404
      ? 'it no longer exists on the hub'
      : err.status === 403
        ? 'your role does not allow it'
        : err.code === 'bad_snooze'
          ? 'the snooze would already have ended'
          : `the hub refused it (${err.status})`;
  return `“${item.label}” was not sent: ${why}.`;
}

async function replayOnce(send: Sender): Promise<ReplayResult> {
  const result: ReplayResult = { sent: 0, dropped: 0, stopped: null };
  const user = await currentOwner();
  for (const item of await pending()) {
    if (item.id === undefined) continue;
    if (item.user !== user) {
      // Taken by someone who is no longer signed in on this device: never sent as the new person.
      await del(STORES.outbox, item.id);
      result.dropped += 1;
      continue;
    }
    if (item.action.kind === 'snooze' && item.action.until * 1000 <= Date.now()) {
      await del(STORES.outbox, item.id);
      result.dropped += 1;
      offlineStatus.notify(`“${item.label}” was not sent: the snooze would already have ended.`);
      continue;
    }
    try {
      await send(item.action);
      await del(STORES.outbox, item.id);
      result.sent += 1;
      offlineStatus.online(); // the hub answered
    } catch (err) {
      if (isSignIn(err)) {
        result.stopped = 'signin';
        await signedOut();
        break;
      }
      if (isUnreachable(err) || (err instanceof ApiError && (err.status === 429 || err.status >= 500 || err.status === 408))) {
        result.stopped = 'unreachable';
        break;
      }
      if (err instanceof ApiError && err.status >= 400 && err.status < 500) {
        await del(STORES.outbox, item.id);
        result.dropped += 1;
        offlineStatus.notify(refusalText(item, err));
        continue;
      }
      result.stopped = 'unreachable'; // anything else: keep it and try later
      break;
    }
  }
  await refreshCount();
  return result;
}
