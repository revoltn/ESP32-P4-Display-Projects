// The Timeline page (FR-WEB-18 to 25): every camera in a row over a shared time axis, bars where events
// happened (green: doorbell or alert; yellow: something seen; grey: nothing found), a range kept in the address
// bar, drag / wheel / pinch / keyboard zoom and pan, a hover preview, and a detail panel that plays the clip.

import { useCallback, useEffect, useMemo, useRef, useState } from 'react';
import { useSearchParams } from 'react-router';
import { api } from '../api/endpoints';
import type { TimelineEvent, TimelineResponse } from '../api/types';
import { TimelineChart, type ChartRow, type RangeChange } from '../components/TimelineChart';
import { ExportDialog } from '../components/ExportDialog';
import { TimelineDetail, type NavDir } from '../components/TimelineDetail';
import { ErrorNotice, Notice } from '../components/ui';
import {
  activePreset,
  centreOn,
  clampRange,
  COLOURS,
  compareStart,
  contains,
  endingAt,
  eventColour,
  eventsAround,
  fetchWindow,
  matchesFilters,
  MAX_SPAN_S,
  MIN_SPAN_S,
  neighbour,
  overlaps,
  parseWall,
  PRESETS,
  presetRange,
  rangeText,
  span,
  stepRange,
  viewFromSearch,
  viewToSearch,
  wallText,
  WHATS,
  zoomRange,
  type Colour,
  type Range,
  type TimelineView,
  type What,
} from '../lib/timeline';
import { canExport } from '../lib/export';
import { useCameras } from '../state/cameras';
import { useLive } from '../state/live';
import { useSession } from '../state/session';
import { useDebounced } from '../state/useResource';

const TICK_MS = 15_000;
const HISTORY_MAX = 20;

interface Loaded {
  window: Range;
  resp: TimelineResponse;
}

function toggle<T>(list: T[], item: T): T[] {
  return list.includes(item) ? list.filter((x) => x !== item) : [...list, item];
}

export function Timeline() {
  const { timeZone, me } = useSession();
  const [exportOpen, setExportOpen] = useState(false);
  const [search, setSearch] = useSearchParams();
  const { cameras, nameOf } = useCameras();
  const [now, setNow] = useState(() => Date.now() / 1000);
  const [view, setView] = useState<TimelineView>(() => viewFromSearch(search, Date.now() / 1000, timeZone));
  const viewRef = useRef(view);
  viewRef.current = view;
  const [history, setHistory] = useState<Range[]>([]);
  const [marker, setMarker] = useState<{ camera: string; t: number } | null>(null);
  const [picked, setPicked] = useState<TimelineEvent | null>(null);
  const [navBusy, setNavBusy] = useState(false);
  const [note, setNote] = useState<string | null>(null);

  // ---- the address bar: written shortly after a change; read again when it changes from outside -------------

  const written = useRef(search.toString());
  useEffect(() => {
    const timer = window.setTimeout(() => {
      const next = viewToSearch(view, timeZone).toString();
      if (next !== written.current) {
        written.current = next;
        setSearch(new URLSearchParams(next), { replace: true });
      }
    }, 250);
    return () => window.clearTimeout(timer);
  }, [view, timeZone, setSearch]);
  useEffect(() => {
    const text = search.toString();
    if (text === written.current) return;
    written.current = text;
    setView(viewFromSearch(search, Date.now() / 1000, timeZone));
  }, [search, timeZone]);

  // ---- the clock: the "now" line, and the range slides while following now ---------------------------------

  useEffect(() => {
    const id = window.setInterval(() => {
      const t = Date.now() / 1000;
      setNow(t);
      setView((v) => (v.follow ? { ...v, range: endingAt(span(v.range), t) } : v));
    }, TICK_MS);
    return () => window.clearInterval(id);
  }, []);

  const changeRange = useCallback((r: Range, change: Partial<RangeChange> & { follow?: boolean } = {}) => {
    const current = viewRef.current;
    const next = clampRange(r);
    if (next.from === current.range.from && next.to === current.range.to && (change.follow ?? false) === current.follow) return;
    if (change.history) setHistory((h) => [...h.slice(-(HISTORY_MAX - 1)), current.range]);
    setView((v) => ({ ...v, range: next, follow: change.follow ?? false }));
  }, []);
  const onChartRange = useCallback((r: Range, change: RangeChange) => changeRange(r, change), [changeRange]);

  const goBack = () => {
    const prev = history[history.length - 1];
    if (!prev) return;
    setHistory((h) => h.slice(0, -1));
    setView((v) => ({ ...v, range: prev, follow: false }));
  };

  // ---- data: one request for the range plus a margin; again when the range leaves it, or on news ---------------

  const [data, setData] = useState<Loaded | null>(null);
  const [error, setError] = useState<unknown>(null);
  const [busy, setBusy] = useState(true);
  const [reload, setReload] = useState(0);
  const dataRef = useRef(data);
  dataRef.current = data;
  const ctrl = useRef<AbortController | null>(null);
  const doneReload = useRef(0);

  const needFetch = !data || !contains(data.window, view.range) || (data.resp.truncated && span(view.range) * 2 < span(data.window));
  useEffect(() => {
    if (!needFetch && reload === doneReload.current) return;
    const timer = window.setTimeout(
      () => {
        doneReload.current = reload;
        ctrl.current?.abort();
        const c = new AbortController();
        ctrl.current = c;
        const win = fetchWindow(viewRef.current.range);
        setBusy(true);
        api.timeline({ from: String(win.from), to: String(win.to) }, c.signal).then(
          (resp) => {
            if (c.signal.aborted) return;
            setData({ window: win, resp });
            setError(null);
            setBusy(false);
          },
          (err: unknown) => {
            if (c.signal.aborted) return;
            setError(err);
            setBusy(false);
          },
        );
      },
      dataRef.current ? 150 : 0,
    );
    return () => window.clearTimeout(timer);
    // The range only matters while it is outside what is loaded.
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [needFetch, reload, needFetch ? view.range.from : 0, needFetch ? view.range.to : 0]);
  useEffect(() => () => ctrl.current?.abort(), []);

  const refetchSoon = useDebounced(() => setReload((n) => n + 1), 700);
  useLive((signal) => {
    const d = dataRef.current;
    const inWindow = (ts: number) => !d || (ts >= d.window.from - 900 && ts < d.window.to);
    switch (signal.t) {
      case 'event':
        if (signal.kind !== 'system' && inWindow(signal.ts)) refetchSoon();
        break;
      case 'alert':
      case 'doorbell':
        if (inWindow(signal.ts)) refetchSoon();
        break;
      case 'event_updated':
        if (d?.resp.events.some((e) => e.id === signal.event)) refetchSoon();
        break;
      case 'resync':
        refetchSoon();
        break;
      default:
        break;
    }
  });

  // ---- what is drawn ----------------------------------------------------------------------------------

  const events = useMemo(() => data?.resp.events ?? [], [data]);
  const visibleCameras = useMemo(() => [...cameras].filter((c) => c.visible).sort((a, b) => a.order - b.order), [cameras]);
  const rowIds = useMemo(() => {
    const ids = visibleCameras.map((c) => c.id);
    // Events from a camera the list does not know (removed since) still get a row.
    const known = new Set(cameras.map((c) => c.id));
    for (const e of events) if (e.camera && !known.has(e.camera) && !ids.includes(e.camera)) ids.push(e.camera);
    return ids;
  }, [visibleCameras, cameras, events]);

  const filters = useMemo(() => ({ hidden: view.hidden, what: view.what, colours: view.colours }), [view.hidden, view.what, view.colours]);
  const filtered = useMemo(
    () => events.filter((e) => e.camera !== null && rowIds.includes(e.camera) && matchesFilters(e, filters)).sort(compareStart),
    [events, rowIds, filters],
  );
  const counts = useMemo(() => {
    const out: Record<string, number> = {};
    for (const e of events) {
      if (!e.camera || !overlaps(e, view.range)) continue;
      if (!matchesFilters(e, { ...filters, hidden: [] })) continue;
      out[e.camera] = (out[e.camera] ?? 0) + 1;
    }
    return out;
  }, [events, filters, view.range]);
  const rows: ChartRow[] = useMemo(
    () =>
      rowIds
        .filter((id) => !view.hidden.includes(id))
        .map((id) => ({ id, name: nameOf(id), events: filtered.filter((e) => e.camera === id && overlaps(e, view.range)) })),
    [rowIds, view.hidden, nameOf, filtered, view.range],
  );

  const truncated = data?.resp.truncated ?? false;
  const notLoaded = useMemo<Range | null>(() => {
    if (!data || !truncated || data.resp.events.length === 0) return null;
    const oldest = Math.min(...data.resp.events.map((e) => e.start));
    return { from: data.window.from, to: oldest };
  }, [data, truncated]);

  // ---- selecting -----------------------------------------------------------------------------------

  const selectedRow = useMemo(
    () => (view.selected ? (events.find((e) => e.id === view.selected) ?? (picked?.id === view.selected ? picked : null)) : null),
    [events, view.selected, picked],
  );

  const select = useCallback((e: TimelineEvent) => {
    setMarker(null);
    setNote(null);
    setPicked(e);
    setView((v) => ({ ...v, selected: e.id }));
  }, []);
  const emptyClick = useCallback((camera: string, t: number) => {
    setNote(null);
    setMarker({ camera, t });
    setView((v) => ({ ...v, selected: null }));
  }, []);
  const closeDetail = useCallback(() => {
    setMarker(null);
    setNote(null);
    setView((v) => ({ ...v, selected: null }));
  }, []);
  const onLoaded = useCallback((e: TimelineEvent | null) => {
    if (e) setPicked((p) => (p && p.id === e.id && p.start === e.start && p.alert === e.alert && p.labels.length === e.labels.length ? p : e));
  }, []);

  /** Bring an event into view (keeping the length) and select it. */
  const show = useCallback(
    (e: TimelineEvent) => {
      select(e);
      if (!overlaps(e, viewRef.current.range)) changeRange(centreOn(viewRef.current.range, e.start), { history: true });
    },
    [select, changeRange],
  );

  const nav = async (dir: NavDir, sameCamera: boolean) => {
    const cur = selectedRow;
    if (!cur) return;
    setNote(null);
    const pool = sameCamera ? filtered.filter((e) => e.camera === cur.camera) : filtered;
    let next = neighbour(pool, cur, dir);
    // Past what is loaded: ask the hub, up to 31 days away.
    const loadedEdge = data ? (dir > 0 ? data.window.to : data.window.from) : null;
    if (!next || (loadedEdge !== null && (dir > 0 ? next.start > loadedEdge : next.start < loadedEdge))) {
      setNavBusy(true);
      try {
        const win = dir > 0 ? { from: cur.start, to: cur.start + MAX_SPAN_S } : { from: cur.start + 1 - MAX_SPAN_S, to: cur.start + 1 };
        const cams = sameCamera && cur.camera ? [cur.camera] : rowIds.filter((id) => !view.hidden.includes(id));
        const resp = await api.timeline({ from: String(win.from), to: String(win.to), order: dir > 0 ? 'asc' : 'desc', limit: 200, camera: cams });
        const candidates = resp.events.filter((e) => matchesFilters(e, filters)).sort(compareStart);
        next = neighbour(candidates, cur, dir) ?? next;
      } catch {
        // keep what the loaded range gave
      } finally {
        setNavBusy(false);
      }
    }
    if (!next) {
      setNote(dir > 0 ? 'No later event that matches the filters.' : 'No earlier event within 31 days that matches the filters.');
      return;
    }
    show(next);
  };

  const markerInfo = useMemo(() => {
    if (!marker) return null;
    const row = filtered.filter((e) => e.camera === marker.camera);
    return { ...marker, ...eventsAround(row, marker.t) };
  }, [marker, filtered]);

  // ---- controls ------------------------------------------------------------------------------------

  const setFilters = (patch: Partial<Pick<TimelineView, 'hidden' | 'what' | 'colours'>>) => setView((v) => ({ ...v, ...patch }));
  const preset = activePreset(view.range, view.follow, now, timeZone);
  const editFrom = (value: string) => {
    const t = parseWall(value, timeZone);
    if (t === null) return;
    const to = Math.min(t + MAX_SPAN_S, Math.max(view.range.to, t + MIN_SPAN_S));
    changeRange({ from: t, to }, { history: true });
  };
  const editTo = (value: string) => {
    const t = parseWall(value, timeZone);
    if (t === null) return;
    const from = Math.max(t - MAX_SPAN_S, Math.min(view.range.from, t - MIN_SPAN_S));
    changeRange({ from, to: t }, { history: true });
  };
  const colourShown = (c: Colour) => view.colours.length === 0 || view.colours.includes(c);
  const toggleColour = (c: Colour) => {
    const shown = COLOURS.map((x) => x.id).filter(colourShown);
    const next = toggle(shown, c);
    setFilters({ colours: next.length === COLOURS.length || next.length === 0 ? [] : next });
  };
  const toggleWhat = (w: What) => setFilters({ what: toggle(view.what, w) });

  const overlayText = !data && busy ? 'Loading the timeline…' : data && rows.every((r) => r.events.length === 0) ? (filtered.length || events.length ? 'No events in this range match the filters.' : 'No events in this range.') : null;

  return (
    <section className="timeline-page">
      <div className="page-head">
        <h1>Timeline</h1>
        <span className="muted small" data-testid="tl-zone">
          Times in {timeZone}
        </span>
        {(busy || needFetch) && data && (
          <span className="muted small" role="status">
            Updating…
          </span>
        )}
        {canExport(me.role) && (
          <button type="button" className="btn btn-small tl-export" onClick={() => setExportOpen(true)} data-testid="tl-export">
            Export…
          </button>
        )}
      </div>

      <div className="tl-controls">
        <div className="tl-range-inputs">
          <label>
            From
            <input
              type="datetime-local"
              step={60}
              value={wallText(view.range.from, timeZone).slice(0, 16)}
              onChange={(e) => editFrom(e.target.value)}
              data-testid="tl-from"
            />
          </label>
          <label>
            To
            <input
              type="datetime-local"
              step={60}
              value={wallText(view.range.to, timeZone).slice(0, 16)}
              onChange={(e) => editTo(e.target.value)}
              data-testid="tl-to"
            />
          </label>
        </div>
        <div className="chips tl-presets" role="group" aria-label="Quick ranges">
          {PRESETS.map((p) => (
            <button
              key={p.id}
              type="button"
              className={`chip ${preset === p.id ? 'chip-on' : ''}`}
              aria-pressed={preset === p.id}
              onClick={() => {
                const r = presetRange(p.id, Date.now() / 1000, timeZone);
                changeRange(r.range, { history: true, follow: r.follow });
              }}
            >
              {p.label}
            </button>
          ))}
        </div>
        <div className="tl-nav" role="group" aria-label="Move and zoom">
          <button type="button" className="btn btn-small" onClick={() => changeRange(stepRange(view.range, -1), { history: true })} aria-label="Earlier: the stretch before" title="Earlier">
            ◀
          </button>
          <button
            type="button"
            className="btn btn-small"
            onClick={() => {
              const t = Date.now() / 1000;
              setNow(t);
              changeRange(endingAt(span(view.range), t), { history: true, follow: true });
            }}
            data-testid="tl-now"
          >
            Now
          </button>
          <button type="button" className="btn btn-small" onClick={() => changeRange(stepRange(view.range, 1), { history: true })} aria-label="Later: the stretch after" title="Later">
            ▶
          </button>
          <button type="button" className="btn btn-small" onClick={() => changeRange(zoomRange(view.range, 2), { history: true })} aria-label="Zoom out" title="Zoom out (−)">
            −
          </button>
          <button type="button" className="btn btn-small" onClick={() => changeRange(zoomRange(view.range, 0.5), { history: true })} aria-label="Zoom in" title="Zoom in (+)">
            +
          </button>
          <button type="button" className="btn btn-small" onClick={goBack} disabled={history.length === 0} data-testid="tl-back" title="The range before the last change">
            ↶ Back
          </button>
          <label className="check tl-follow">
            <input
              type="checkbox"
              checked={view.follow}
              onChange={(e) => {
                if (e.target.checked) changeRange(endingAt(span(view.range), Date.now() / 1000), { history: true, follow: true });
                else setView((v) => ({ ...v, follow: false }));
              }}
            />
            Follow now
          </label>
        </div>
        <div className="tl-range-text" data-testid="tl-range-text">
          {rangeText(view.range, timeZone)}
        </div>
      </div>

      <div className="tl-filters" aria-label="Filters" role="group">
        <div className="chips" role="group" aria-label="Cameras shown">
          <span className="tl-filter-label">Cameras</span>
          {visibleCameras.map((c) => {
            const shown = !view.hidden.includes(c.id);
            return (
              <button
                key={c.id}
                type="button"
                className={`chip ${shown ? 'chip-on' : ''}`}
                aria-pressed={shown}
                onClick={() => setFilters({ hidden: toggle(view.hidden, c.id) })}
                title={shown ? `Hide ${c.name}` : `Show ${c.name}`}
              >
                {c.name} <span className="tl-chip-count">{counts[c.id] ?? 0}</span>
              </button>
            );
          })}
        </div>
        <div className="chips" role="group" aria-label="What was seen">
          <span className="tl-filter-label">Seen</span>
          <button type="button" className={`chip ${view.what.length === 0 ? 'chip-on' : ''}`} aria-pressed={view.what.length === 0} onClick={() => setFilters({ what: [] })}>
            Anything
          </button>
          {WHATS.map((w) => (
            <button key={w.id} type="button" className={`chip ${view.what.includes(w.id) ? 'chip-on' : ''}`} aria-pressed={view.what.includes(w.id)} onClick={() => toggleWhat(w.id)}>
              {w.label}
            </button>
          ))}
        </div>
        <div className="tl-legend" role="group" aria-label="Colours shown">
          {COLOURS.map((c) => (
            <button
              key={c.id}
              type="button"
              className={`tl-legend-item${colourShown(c.id) ? '' : ' tl-legend-off'}`}
              aria-pressed={colourShown(c.id)}
              onClick={() => toggleColour(c.id)}
              title={`${c.help}. Click to ${colourShown(c.id) ? 'hide' : 'show'} these.`}
              data-testid={`tl-legend-${c.id}`}
            >
              <span className={`tl-swatch tl-${c.id}`} aria-hidden="true" />
              {c.label}
            </button>
          ))}
          <span className="tl-legend-note muted small">
            <span className="tl-swatch tl-blue tl-swatch-bell" aria-hidden="true" /> a press is a tall marker with a bell · <span className="tl-swatch tl-grey tl-swatch-cluster" aria-hidden="true">3</span> several events, click to zoom
          </span>
        </div>
      </div>

      {error ? <ErrorNotice error={error} retry={() => setReload((n) => n + 1)} what="the timeline" /> : null}
      {truncated && data && (
        <Notice kind="warn">
          More than {data.resp.cap.toLocaleString('en')} events in this stretch: the newest are shown
          {notLoaded ? `, from ${rangeText({ from: notLoaded.to, to: data.window.to }, timeZone).split(' – ')[0]}` : ''}. Zoom in to see them all.
        </Notice>
      )}
      {cameras.length === 0 && data && <p className="empty">No cameras yet. They appear here with their first clip.</p>}

      <TimelineChart
        range={view.range}
        timeZone={timeZone}
        now={now}
        rows={rows}
        selectedId={view.selected}
        marker={marker}
        notLoaded={notLoaded}
        overlayText={overlayText}
        onRange={onChartRange}
        onSelect={select}
        onEmptyClick={emptyClick}
      />

      <details className="tl-help">
        <summary>How to use the timeline</summary>
        <ul>
          <li>Drag across the bars to zoom into that time (Esc cancels). Double-click zooms out; ↶ Back goes to the range before.</li>
          <li>Shift + drag, or drag with the middle button, moves along. So do sideways scrolling and Shift + wheel.</li>
          <li>Ctrl + wheel (or a trackpad pinch) zooms around the pointer. A plain wheel scrolls the page as usual.</li>
          <li>Keyboard: arrow keys move along, + and − zoom; Tab reaches the bars, arrow keys go from bar to bar, Enter shows one.</li>
          <li>On a phone: drag sideways to zoom into a time, pinch or move with two fingers, tap a bar to see it.</li>
          <li>{COLOURS.map((c) => `${c.label}: ${c.help.toLowerCase()}`).join('. ')}.</li>
        </ul>
      </details>

      <TimelineDetail
        selectedId={view.selected}
        marker={markerInfo}
        nameOf={nameOf}
        timeZone={timeZone}
        now={now}
        onClose={closeDetail}
        onNav={(dir, same) => void nav(dir, same)}
        onPick={show}
        onLoaded={onLoaded}
        navBusy={navBusy}
        note={note}
      />
      {canExport(me.role) && (
        <ExportDialog
          open={exportOpen}
          onClose={() => setExportOpen(false)}
          range={view.range}
          cameras={rowIds.map((id) => ({ id, name: nameOf(id) }))}
          shown={rowIds.filter((id) => !view.hidden.includes(id))}
          timeZone={timeZone}
        />
      )}
      <span hidden data-testid="tl-loaded" data-count={events.length} data-colour-counts={JSON.stringify(countColours(filtered))} />
    </section>
  );
}

function countColours(events: TimelineEvent[]): Record<Colour, number> {
  const out: Record<Colour, number> = { blue: 0, green: 0, yellow: 0, grey: 0 };
  for (const e of events) out[eventColour(e)]++;
  return out;
}
