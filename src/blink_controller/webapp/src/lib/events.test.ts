import { describe, expect, it } from 'vitest';
import { BNE, event } from '../test/fixtures';
import {
  DEFAULT_FILTERS,
  EMPTY_LIST,
  eventListReducer,
  filtersFromSearch,
  filtersToQuery,
  filtersToSearch,
  matchesFilters,
  type EventFilters,
  type EventListState,
} from './events';

const at = (iso: string) => Date.parse(iso) / 1000;

describe('filters in the address bar', () => {
  it('round-trips', () => {
    const f: EventFilters = {
      cameras: ['front', 'side'],
      kind: 'all',
      from: '2026-11-18',
      to: '2026-11-20',
      pinned: true,
      reviewed: false,
      labels: ['person', 'animal'],
      unread: true,
    };
    expect(filtersFromSearch(filtersToSearch(f))).toEqual(f);
    expect(filtersToSearch(DEFAULT_FILTERS).toString()).toBe('');
  });

  it('ignores junk', () => {
    expect(filtersFromSearch(new URLSearchParams('kind=bogus&from=yesterday&pinned=maybe'))).toEqual(DEFAULT_FILTERS);
  });

  it('turns days in the hub zone into an exclusive epoch range', () => {
    const q = filtersToQuery({ ...DEFAULT_FILTERS, from: '2026-11-20', to: '2026-11-20', cameras: ['front'] }, BNE, 'cur', 25);
    expect(q).toEqual({
      kind: 'camera',
      limit: 25,
      camera: ['front'],
      from: String(at('2026-11-19T14:00:00Z')),
      to: String(at('2026-11-20T14:00:00Z')),
      cursor: 'cur',
    });
  });
});

describe('label and unread filters', () => {
  it('are in the address as label=person&label=animal and unread=yes, and read back from comma lists too', () => {
    const f = { ...DEFAULT_FILTERS, labels: ['person' as const, 'animal' as const], unread: true };
    expect(filtersToSearch(f).toString()).toBe('label=person&label=animal&unread=yes');
    expect(filtersFromSearch(new URLSearchParams('label=person,vehicle&label=person&label=cat&unread=no'))).toEqual({
      ...DEFAULT_FILTERS,
      labels: ['person', 'vehicle'],
      unread: false,
    });
  });

  it('go to the hub as label (repeated) and unread', () => {
    const q = filtersToQuery({ ...DEFAULT_FILTERS, labels: ['person', 'vehicle'], unread: true }, BNE);
    expect(q).toMatchObject({ label: ['person', 'vehicle'], unread: true });
    expect(filtersToQuery(DEFAULT_FILTERS, BNE)).not.toHaveProperty('label');
    expect(filtersToQuery(DEFAULT_FILTERS, BNE)).not.toHaveProperty('unread');
  });

  it('decide whether a live event belongs in the list', () => {
    const seen = event({ labels: [{ label: 'person', score: 0.9, frames: 3 }], unread: true });
    expect(matchesFilters(seen, { ...DEFAULT_FILTERS, labels: ['person'] }, BNE)).toBe(true);
    expect(matchesFilters(seen, { ...DEFAULT_FILTERS, labels: ['vehicle', 'person'] }, BNE)).toBe(true);
    expect(matchesFilters(seen, { ...DEFAULT_FILTERS, labels: ['vehicle'] }, BNE)).toBe(false);
    expect(matchesFilters(event(), { ...DEFAULT_FILTERS, labels: ['person'] }, BNE)).toBe(false); // not analysed yet
    expect(matchesFilters(seen, { ...DEFAULT_FILTERS, unread: true }, BNE)).toBe(true);
    expect(matchesFilters({ ...seen, unread: false }, { ...DEFAULT_FILTERS, unread: true }, BNE)).toBe(false);
    expect(matchesFilters({ ...seen, unread: false }, { ...DEFAULT_FILTERS, unread: false }, BNE)).toBe(true);
  });
});

describe('matching a live event against the filters', () => {
  const ev = event({ ts: at('2026-11-19T14:30:00Z'), camera_id: 'front' }); // 20 Nov 00:30 in Brisbane
  it('follows the hub rules', () => {
    expect(matchesFilters(ev, DEFAULT_FILTERS, BNE)).toBe(true);
    expect(matchesFilters(ev, { ...DEFAULT_FILTERS, kind: 'system' }, BNE)).toBe(false);
    expect(matchesFilters(ev, { ...DEFAULT_FILTERS, cameras: ['side'] }, BNE)).toBe(false);
    expect(matchesFilters(ev, { ...DEFAULT_FILTERS, from: '2026-11-20', to: '2026-11-20' }, BNE)).toBe(true);
    // By the browser's zone (New York) this was 19 Nov; by the hub's it is 20 Nov.
    expect(matchesFilters(ev, { ...DEFAULT_FILTERS, to: '2026-11-19' }, BNE)).toBe(false);
    expect(matchesFilters(ev, { ...DEFAULT_FILTERS, reviewed: true }, BNE)).toBe(false);
    expect(matchesFilters({ ...ev, pinned: true }, { ...DEFAULT_FILTERS, pinned: true }, BNE)).toBe(true);
  });
});

describe('merging live updates into the loaded list', () => {
  const a = event({ id: 'a', ts: 300 });
  const b = event({ id: 'b', ts: 200 });
  const c = event({ id: 'c', ts: 100 });
  const loaded = (nextCursor: string | null = null): EventListState =>
    eventListReducer(EMPTY_LIST, { type: 'reset', events: [b, a, c], nextCursor });
  const up = (s: EventListState, ev: ReturnType<typeof event>, filters = DEFAULT_FILTERS) =>
    eventListReducer(s, { type: 'upsert', event: ev, filters, timeZone: BNE, live: true });

  it('keeps the hub order, newest first', () => {
    expect(loaded().events.map((e) => e.id)).toEqual(['a', 'b', 'c']);
  });

  it('puts a new event in its place and marks it fresh', () => {
    const s = up(loaded(), event({ id: 'n', ts: 250 }));
    expect(s.events.map((e) => e.id)).toEqual(['a', 'n', 'b', 'c']);
    expect(s.fresh).toEqual(['n']);
  });

  it('replaces a changed event without moving or duplicating it', () => {
    const s = up(loaded(), { ...b, reviewed: true, reviewed_by: ['kim'] });
    expect(s.events.map((e) => e.id)).toEqual(['a', 'b', 'c']);
    expect(s.events[1]!.reviewed).toBe(true);
    expect(s.fresh).toEqual([]);
  });

  it('drops an event that no longer matches the filters', () => {
    const filters = { ...DEFAULT_FILTERS, reviewed: false };
    const s = up(loaded(), { ...b, reviewed: true }, filters);
    expect(s.events.map((e) => e.id)).toEqual(['a', 'c']);
  });

  it('ignores a new event that does not match', () => {
    const s = up(loaded(), event({ id: 'sys', kind: 'system', ts: 999, camera_id: null }));
    expect(s.events.map((e) => e.id)).toEqual(['a', 'b', 'c']);
  });

  it('leaves an older event to "Load more" when more pages exist', () => {
    const s = up(loaded('cursor'), event({ id: 'old', ts: 50 }));
    expect(s.events.map((e) => e.id)).toEqual(['a', 'b', 'c']);
    const t = up(loaded(null), event({ id: 'old', ts: 50 }));
    expect(t.events.map((e) => e.id)).toEqual(['a', 'b', 'c', 'old']);
  });

  it('removes deleted events and dedupes pages', () => {
    let s = eventListReducer(loaded('x'), { type: 'remove', id: 'b' });
    expect(s.events.map((e) => e.id)).toEqual(['a', 'c']);
    s = eventListReducer(s, { type: 'more', events: [c, event({ id: 'd', ts: 10 })], nextCursor: null });
    expect(s.events.map((e) => e.id)).toEqual(['a', 'c', 'd']);
    expect(s.nextCursor).toBeNull();
  });

  it('breaks ties on time by id, like the hub', () => {
    const s = eventListReducer(EMPTY_LIST, { type: 'reset', events: [event({ id: 'x1', ts: 5 }), event({ id: 'x2', ts: 5 })], nextCursor: null });
    expect(s.events.map((e) => e.id)).toEqual(['x2', 'x1']);
  });
});
