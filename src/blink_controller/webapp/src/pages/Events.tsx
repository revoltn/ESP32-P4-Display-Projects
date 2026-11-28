import { useCallback, useEffect, useMemo, useReducer, useRef, useState } from 'react';
import { Link, useLocation, useSearchParams } from 'react-router';
import { ApiError } from '../api/client';
import { api, describeError } from '../api/endpoints';
import type { AlertLabel, HubEvent } from '../api/types';
import { Badge, ErrorNotice, Loading, Notice } from '../components/ui';
import {
  DEFAULT_FILTERS,
  EMPTY_LIST,
  eventListReducer,
  filtersFromSearch,
  filtersToQuery,
  filtersToSearch,
  KIND_FILTERS,
  kindMatches,
  LABEL_FILTERS,
  type EventFilters,
  type KindFilter,
} from '../lib/events';
import { labelText } from '../lib/alerts';
import { markAllReviewed } from '../lib/offline/actions';
import { kindText } from '../lib/format';
import { duration, formatEventTime } from '../lib/time';
import { useAlerts } from '../state/alerts';
import { useCameras } from '../state/cameras';
import { useLive } from '../state/live';
import { useSession } from '../state/session';

const PAGE = 50;

function triValue(v: boolean | null): string {
  return v === null ? '' : v ? 'yes' : 'no';
}
function triParse(v: string): boolean | null {
  return v === 'yes' ? true : v === 'no' ? false : null;
}

function Filters({ filters, onChange, cameras }: {
  filters: EventFilters;
  onChange: (f: EventFilters) => void;
  cameras: { id: string; name: string }[];
}) {
  const set = (patch: Partial<EventFilters>) => onChange({ ...filters, ...patch });
  const toggleCamera = (id: string) =>
    set({ cameras: filters.cameras.includes(id) ? filters.cameras.filter((c) => c !== id) : [...filters.cameras, id] });
  const isDefault = filtersToSearch(filters).toString() === '';
  const toggleLabel = (l: AlertLabel) =>
    set({ labels: filters.labels.includes(l) ? filters.labels.filter((x) => x !== l) : [...filters.labels, l] });
  const active = [filters.kind !== 'camera', filters.from, filters.to, filters.reviewed !== null, filters.pinned !== null].filter(Boolean).length;
  // Open on wide screens; on a phone the list comes first.
  const [wide] = useState(() => typeof window === 'undefined' || !window.matchMedia || window.matchMedia('(min-width: 641px)').matches);
  return (
    <form className="filters" onSubmit={(e) => e.preventDefault()} aria-label="Filters">
      <div className="chips" role="group" aria-label="Cameras">
        <button type="button" className={`chip ${filters.cameras.length === 0 ? 'chip-on' : ''}`} onClick={() => set({ cameras: [] })} aria-pressed={filters.cameras.length === 0}>
          All cameras
        </button>
        {cameras.map((c) => (
          <button
            key={c.id}
            type="button"
            className={`chip ${filters.cameras.includes(c.id) ? 'chip-on' : ''}`}
            aria-pressed={filters.cameras.includes(c.id)}
            onClick={() => toggleCamera(c.id)}
          >
            {c.name}
          </button>
        ))}
      </div>
      <div className="chips" role="group" aria-label="What was seen">
        {LABEL_FILTERS.map((l) => (
          <button
            key={l.value}
            type="button"
            className={`chip ${filters.labels.includes(l.value) ? 'chip-on' : ''}`}
            aria-pressed={filters.labels.includes(l.value)}
            onClick={() => toggleLabel(l.value)}
          >
            {l.label}
          </button>
        ))}
        <button
          type="button"
          className={`chip ${filters.unread === true ? 'chip-on' : ''}`}
          aria-pressed={filters.unread === true}
          onClick={() => set({ unread: filters.unread === true ? null : true })}
        >
          Unread
        </button>
      </div>
      <details className="filter-more" open={wide || active > 0 || undefined}>
        <summary>Filters{active > 0 ? ` (${active} on)` : ''}</summary>
        <div className="filter-row">
          <label>
            Kind
            <select value={filters.kind} onChange={(e) => set({ kind: e.target.value as KindFilter })}>
              {KIND_FILTERS.map((k) => (
                <option key={k.value} value={k.value}>
                  {k.label}
                </option>
              ))}
            </select>
          </label>
          <label>
            From
            <input type="date" value={filters.from ?? ''} max={filters.to ?? undefined} onChange={(e) => set({ from: e.target.value || null })} />
          </label>
          <label>
            To
            <input type="date" value={filters.to ?? ''} min={filters.from ?? undefined} onChange={(e) => set({ to: e.target.value || null })} />
          </label>
          <label>
            Reviewed
            <select value={triValue(filters.reviewed)} onChange={(e) => set({ reviewed: triParse(e.target.value) })}>
              <option value="">Any</option>
              <option value="no">Not reviewed</option>
              <option value="yes">Reviewed</option>
            </select>
          </label>
          <label>
            Pinned
            <select value={triValue(filters.pinned)} onChange={(e) => set({ pinned: triParse(e.target.value) })}>
              <option value="">Any</option>
              <option value="yes">Pinned</option>
              <option value="no">Not pinned</option>
            </select>
          </label>
        </div>
      </details>
      {!isDefault && (
        <button type="button" className="btn-link clear-filters" onClick={() => onChange(DEFAULT_FILTERS)}>
          Clear filters
        </button>
      )}
    </form>
  );
}

function EventRow({ ev, name, timeZone, fresh, back }: { ev: HubEvent; name: string; timeZone: string; fresh: boolean; back: string }) {
  const system = ev.kind === 'system';
  return (
    <li
      className={`event-row${fresh ? ' fresh' : ''}${ev.reviewed ? ' reviewed' : ''}${ev.unread ? ' unread' : ''}`}
      data-testid="event-row"
      data-event-id={ev.id}
      data-unread={ev.unread ? 'true' : undefined}
    >
      <Link to={`/events/${encodeURIComponent(ev.id)}`} state={{ back }} className="event-link">
        <span className="event-thumb">
          {ev.thumb_url ? (
            <img src={ev.thumb_url} alt="" width={160} height={90} loading="lazy" decoding="async" />
          ) : (
            <span className="thumb-empty" aria-hidden="true">
              {system ? 'ⓘ' : '…'}
            </span>
          )}
        </span>
        <span className="event-text">
          <span className="event-title">
            <strong>{system ? 'Hub' : name}</strong> <Badge tone={system ? 'neutral' : ev.kind === 'doorbell' ? 'warn' : 'info'}>{kindText(ev.kind)}</Badge>
            {fresh && <Badge tone="ok">new</Badge>}
            {(ev.labels ?? []).length > 0 && (
              <span className="event-labels" data-testid="event-labels">
                {(ev.labels ?? []).map((l) => (
                  <Badge key={l.label} tone="info" title={`${Math.round(l.score * 100)} % sure, in ${l.frames} picture${l.frames === 1 ? '' : 's'}`}>
                    {labelText(l.label)}
                  </Badge>
                ))}
              </span>
            )}
          </span>
          <span className="event-time" data-testid="event-time">
            {formatEventTime(ev, timeZone)}
            {ev.clip?.duration_s ? <span className="muted"> · {duration(ev.clip.duration_s)}</span> : null}
          </span>
          {system && ev.message && <span className="event-message muted">{ev.message}</span>}
          <span className="event-flags">
            {ev.pinned && <Badge tone="warn">Pinned</Badge>}
            {ev.unread && <Badge tone="info">Unread</Badge>}
            {ev.reviewed ? <Badge tone="ok">Reviewed</Badge> : !system && <Badge>Not reviewed</Badge>}
          </span>
        </span>
      </Link>
    </li>
  );
}

export function Events() {
  const { timeZone } = useSession();
  const location = useLocation();
  const [search, setSearch] = useSearchParams();
  const filters = useMemo(() => filtersFromSearch(search), [search]);
  const filterKey = filtersToSearch(filters).toString();
  const { cameras, nameOf } = useCameras();
  const [list, dispatch] = useReducer(eventListReducer, EMPTY_LIST);
  const [status, setStatus] = useState<'loading' | 'ready' | 'error'>('loading');
  const [error, setError] = useState<unknown>(null);
  const [moreBusy, setMoreBusy] = useState(false);
  const [moreError, setMoreError] = useState<unknown>(null);
  const alerts = useAlerts();
  const [markBusy, setMarkBusy] = useState(false);
  const [markNote, setMarkNote] = useState<{ kind: 'ok' | 'error'; text: string } | null>(null);
  const generation = useRef(0);
  const filtersRef = useRef(filters);
  filtersRef.current = filters;

  const loadFirst = useCallback(
    async (quiet: boolean) => {
      const gen = ++generation.current;
      if (!quiet) setStatus('loading');
      try {
        const page = await api.events(filtersToQuery(filtersRef.current, timeZone, null, PAGE));
        if (gen !== generation.current) return;
        dispatch({ type: 'reset', events: page.events, nextCursor: page.next_cursor });
        setStatus('ready');
        setError(null);
      } catch (err) {
        if (gen !== generation.current) return;
        setError(err);
        setStatus('error');
      }
    },
    [timeZone],
  );

  useEffect(() => {
    void loadFirst(false);
  }, [filterKey, loadFirst]);

  const loadMore = async () => {
    if (!list.nextCursor) return;
    const gen = generation.current;
    setMoreBusy(true);
    setMoreError(null);
    try {
      const page = await api.events(filtersToQuery(filters, timeZone, list.nextCursor, PAGE));
      if (gen === generation.current) dispatch({ type: 'more', events: page.events, nextCursor: page.next_cursor });
    } catch (err) {
      setMoreError(err);
    } finally {
      setMoreBusy(false);
    }
  };

  const fetchAndMerge = useCallback(
    async (id: string, live: boolean) => {
      const gen = generation.current;
      try {
        const ev = await api.event(id);
        if (gen === generation.current) dispatch({ type: 'upsert', event: ev, filters: filtersRef.current, timeZone, live });
      } catch (err) {
        // Gone already (deleted, or pruned): nothing to show. Other failures: the next resync fixes it.
        if (gen === generation.current && err instanceof ApiError && err.status === 404) dispatch({ type: 'remove', id });
      }
    },
    [timeZone],
  );

  const listRef = useRef(list);
  listRef.current = list;
  useLive((signal) => {
    if (signal.t === 'event') {
      if (kindMatches(signal.kind, filtersRef.current.kind)) void fetchAndMerge(signal.event, true);
    } else if (signal.t === 'event_updated') {
      if (signal.change === 'deleted') dispatch({ type: 'remove', id: signal.event });
      else if (listRef.current.events.some((e) => e.id === signal.event)) void fetchAndMerge(signal.event, false);
      // The detector's answer comes after the event: a label filter may only match now.
      else if (signal.change === 'analysis' && filtersRef.current.labels.length > 0) void fetchAndMerge(signal.event, true);
    } else if (signal.t === 'resync') {
      void loadFirst(true);
    }
  });

  const markAll = async () => {
    setMarkBusy(true);
    setMarkNote(null);
    try {
      const { queued } = await markAllReviewed(); // offline: kept and sent later (lib/offline/actions.ts)
      if (queued) {
        setMarkNote({ kind: 'ok', text: 'Marked as read here. Waiting to send: the hub is told when it can be reached.' });
        return;
      }
      setMarkNote({ kind: 'ok', text: 'Everything up to now is marked as read for you.' });
      await loadFirst(true);
      alerts.refresh();
    } catch (err) {
      setMarkNote({ kind: 'error', text: describeError(err) });
    } finally {
      setMarkBusy(false);
    }
  };

  const setFilters = (f: EventFilters) => setSearch(filtersToSearch(f), { replace: true });
  const back = `${location.pathname}${location.search}`;
  const fresh = new Set(list.fresh);

  return (
    <section>
      <div className="page-head">
        <h1>Events</h1>
        <span className="muted small">Times in {timeZone}</span>
        <button type="button" className="btn btn-small" onClick={markAll} disabled={markBusy} data-testid="mark-all">
          {markBusy ? 'Marking…' : 'Mark all reviewed'}
        </button>
      </div>
      {markNote && (
        <Notice kind={markNote.kind} onClose={() => setMarkNote(null)}>
          {markNote.text}
        </Notice>
      )}
      <Filters filters={filters} onChange={setFilters} cameras={cameras} />
      {status === 'error' && <ErrorNotice error={error} retry={() => void loadFirst(false)} what="the events" />}
      {status === 'loading' && <Loading what="events" />}
      {status === 'ready' && list.events.length === 0 && <p className="empty">No events match these filters.</p>}
      {list.events.length > 0 && status !== 'loading' && (
        <ul className="event-list" aria-label="Events">
          {list.events.map((ev) => (
            <EventRow key={ev.id} ev={ev} name={nameOf(ev.camera_id)} timeZone={timeZone} fresh={fresh.has(ev.id)} back={back} />
          ))}
        </ul>
      )}
      {moreError ? <ErrorNotice error={moreError} retry={loadMore} what="more events" /> : null}
      {status === 'ready' && list.nextCursor && (
        <div className="more">
          <button type="button" className="btn" onClick={loadMore} disabled={moreBusy}>
            {moreBusy ? 'Loading…' : 'Load more'}
          </button>
        </div>
      )}
    </section>
  );
}
