// The events list: filters (kept in the address bar), the hub query they make, and how a live
// update changes a loaded list without a reload.

import type { EventsQuery } from '../api/endpoints';
import type { AlertLabel, HubEvent } from '../api/types';
import { nextDay, zonedDayStart } from './time';

export type KindFilter = 'camera' | 'motion' | 'doorbell' | 'system' | 'all';
export const KIND_FILTERS: { value: KindFilter; label: string }[] = [
  { value: 'camera', label: 'Motion and doorbell' },
  { value: 'motion', label: 'Motion' },
  { value: 'doorbell', label: 'Doorbell' },
  { value: 'system', label: 'System' },
  { value: 'all', label: 'Everything' },
];

export interface EventFilters {
  cameras: string[];
  kind: KindFilter;
  /** First day shown, YYYY-MM-DD in the hub's zone. */
  from: string | null;
  /** Last day shown (inclusive), YYYY-MM-DD in the hub's zone. */
  to: string | null;
  pinned: boolean | null;
  reviewed: boolean | null;
  /** What the detector saw: any of these. Empty = no filter. */
  labels: AlertLabel[];
  /** Only what this user has not read yet. */
  unread: boolean | null;
}

export const LABEL_FILTERS: { value: AlertLabel; label: string }[] = [
  { value: 'person', label: 'Person' },
  { value: 'vehicle', label: 'Vehicle' },
  { value: 'animal', label: 'Animal' },
];

export const DEFAULT_FILTERS: EventFilters = {
  cameras: [],
  kind: 'camera',
  from: null,
  to: null,
  pinned: null,
  reviewed: null,
  labels: [],
  unread: null,
};

const DAY = /^\d{4}-\d{2}-\d{2}$/;

function triState(value: string | null): boolean | null {
  if (value === 'yes' || value === 'true') return true;
  if (value === 'no' || value === 'false') return false;
  return null;
}

export function filtersFromSearch(params: URLSearchParams): EventFilters {
  const kind = params.get('kind') as KindFilter | null;
  const from = params.get('from');
  const to = params.get('to');
  return {
    cameras: params.getAll('camera').flatMap((c) => c.split(',')).map((c) => c.trim()).filter(Boolean),
    kind: kind && KIND_FILTERS.some((k) => k.value === kind) ? kind : 'camera',
    from: from && DAY.test(from) ? from : null,
    to: to && DAY.test(to) ? to : null,
    pinned: triState(params.get('pinned')),
    reviewed: triState(params.get('reviewed')),
    labels: params
      .getAll('label')
      .flatMap((l) => l.split(','))
      .map((l) => l.trim())
      .filter((l, i, all): l is AlertLabel => LABEL_FILTERS.some((f) => f.value === l) && all.indexOf(l) === i),
    unread: triState(params.get('unread')),
  };
}

export function filtersToSearch(f: EventFilters): URLSearchParams {
  const p = new URLSearchParams();
  for (const c of f.cameras) p.append('camera', c);
  if (f.kind !== 'camera') p.set('kind', f.kind);
  if (f.from) p.set('from', f.from);
  if (f.to) p.set('to', f.to);
  if (f.pinned !== null) p.set('pinned', f.pinned ? 'yes' : 'no');
  if (f.reviewed !== null) p.set('reviewed', f.reviewed ? 'yes' : 'no');
  for (const l of f.labels) p.append('label', l);
  if (f.unread !== null) p.set('unread', f.unread ? 'yes' : 'no');
  return p;
}

export function sameFilters(a: EventFilters, b: EventFilters): boolean {
  return filtersToSearch(a).toString() === filtersToSearch(b).toString();
}

/** Day bounds in epoch seconds: [start of `from`, start of the day after `to`). */
export function filterRange(f: EventFilters, timeZone: string): { since: number | null; until: number | null } {
  return {
    since: f.from ? zonedDayStart(f.from, timeZone) : null,
    until: f.to ? zonedDayStart(nextDay(f.to), timeZone) : null,
  };
}

export function filtersToQuery(f: EventFilters, timeZone: string, cursor: string | null = null, limit = 50): EventsQuery {
  const { since, until } = filterRange(f, timeZone);
  const query: EventsQuery = { kind: f.kind, limit };
  if (f.cameras.length) query.camera = f.cameras;
  if (since !== null) query.from = String(since);
  if (until !== null) query.to = String(until);
  if (f.pinned !== null) query.pinned = f.pinned;
  if (f.reviewed !== null) query.reviewed = f.reviewed;
  if (f.labels.length) query.label = f.labels;
  if (f.unread !== null) query.unread = f.unread;
  if (cursor) query.cursor = cursor;
  return query;
}

export function kindMatches(kind: string, filter: KindFilter): boolean {
  switch (filter) {
    case 'all':
      return true;
    case 'camera':
      return kind === 'motion' || kind === 'doorbell';
    default:
      return kind === filter;
  }
}

/** Would the hub list this event under these filters? Mirrors EventStore.list_rows. */
export function matchesFilters(ev: HubEvent, f: EventFilters, timeZone: string): boolean {
  if (!kindMatches(ev.kind, f.kind)) return false;
  if (f.cameras.length && (!ev.camera_id || !f.cameras.includes(ev.camera_id))) return false;
  const { since, until } = filterRange(f, timeZone);
  if (since !== null && ev.ts < since) return false;
  if (until !== null && ev.ts >= until) return false;
  if (f.pinned !== null && ev.pinned !== f.pinned) return false;
  if (f.reviewed !== null && ev.reviewed !== f.reviewed) return false;
  if (f.labels.length && !(ev.labels ?? []).some((l) => f.labels.includes(l.label))) return false;
  if (f.unread !== null && (ev.unread ?? false) !== f.unread) return false;
  return true;
}

/** The hub's order: newest first, then id descending. Negative when `a` comes first. */
export function compareEvents(a: Pick<HubEvent, 'ts' | 'id'>, b: Pick<HubEvent, 'ts' | 'id'>): number {
  if (a.ts !== b.ts) return b.ts - a.ts;
  return a.id < b.id ? 1 : a.id > b.id ? -1 : 0;
}

// ---- the loaded list --------------------------------------------------------------------------------

export interface EventListState {
  events: HubEvent[];
  nextCursor: string | null;
  /** Ids that arrived live since the list was loaded, for a short highlight. */
  fresh: string[];
}

export const EMPTY_LIST: EventListState = { events: [], nextCursor: null, fresh: [] };

export type EventListAction =
  | { type: 'reset'; events: HubEvent[]; nextCursor: string | null }
  | { type: 'more'; events: HubEvent[]; nextCursor: string | null }
  | { type: 'upsert'; event: HubEvent; filters: EventFilters; timeZone: string; live?: boolean }
  | { type: 'remove'; id: string };

export function eventListReducer(state: EventListState, action: EventListAction): EventListState {
  switch (action.type) {
    case 'reset':
      return { events: [...action.events].sort(compareEvents), nextCursor: action.nextCursor, fresh: [] };
    case 'more': {
      const seen = new Set(state.events.map((e) => e.id));
      const added = action.events.filter((e) => !seen.has(e.id));
      return { ...state, events: [...state.events, ...added].sort(compareEvents), nextCursor: action.nextCursor };
    }
    case 'remove': {
      if (!state.events.some((e) => e.id === action.id)) return state;
      return { ...state, events: state.events.filter((e) => e.id !== action.id), fresh: state.fresh.filter((id) => id !== action.id) };
    }
    case 'upsert': {
      const { event } = action;
      const index = state.events.findIndex((e) => e.id === event.id);
      if (!matchesFilters(event, action.filters, action.timeZone)) {
        return index === -1 ? state : eventListReducer(state, { type: 'remove', id: event.id });
      }
      if (index !== -1) {
        const events = [...state.events];
        events[index] = event;
        return { ...state, events: events.sort(compareEvents) };
      }
      // Not loaded yet. When more pages exist and the event sorts after the last loaded one, it
      // belongs to a page not fetched yet: "Load more" brings it in its place.
      const last = state.events[state.events.length - 1];
      if (state.nextCursor !== null && last && compareEvents(event, last) > 0) return state;
      return {
        ...state,
        events: [...state.events, event].sort(compareEvents),
        fresh: action.live ? [...state.fresh, event.id] : state.fresh,
      };
    }
  }
}
