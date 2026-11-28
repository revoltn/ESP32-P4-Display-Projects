// The timeline itself: a time axis, one track per camera with its bars and clusters, and the pointer, wheel,
// touch and keyboard handling. Plain absolutely positioned elements, not a chart library and not a canvas:
// clustering keeps a row to a few hundred elements at most, and real buttons give focus, Enter and screen-reader
// names for free. The pure maths is in lib/timeline.ts.

import {
  memo,
  useCallback,
  useEffect,
  useMemo,
  useRef,
  useState,
  type KeyboardEvent as ReactKeyboardEvent,
  type MouseEvent as ReactMouseEvent,
  type PointerEvent as ReactPointerEvent,
  type RefObject,
} from 'react';
import { api } from '../api/endpoints';
import type { TimelineEvent } from '../api/types';
import { duration } from '../lib/time';
import {
  barLabel,
  chooseStep,
  clockText,
  clusterRange,
  clusterText,
  COLOURS,
  dayText,
  eventColour,
  eventLength,
  labelsText,
  layoutRow,
  makeScale,
  makeTicks,
  nearestEvent,
  panRange,
  segments,
  span,
  whatText,
  whenText,
  zoomRange,
  type Range,
  type RowItem,
} from '../lib/timeline';
import { BellIcon } from './BellIcon';

export interface ChartRow {
  id: string;
  name: string;
  /** Events overlapping the range that pass the filters, oldest first. */
  events: TimelineEvent[];
}

export interface RangeChange {
  /** Put the current range on the "Back" list first. */
  history: boolean;
}

export interface TimelineChartProps {
  range: Range;
  timeZone: string;
  now: number;
  rows: ChartRow[];
  selectedId: string | null;
  /** A clicked time with no event (a dashed line). */
  marker: { camera: string; t: number } | null;
  /** Shaded and labelled: the hub's answer was cut, so events here are not loaded. */
  notLoaded: Range | null;
  /** Shown over the empty tracks ("No events in this range", "Loading…"). */
  overlayText: string | null;
  onRange: (r: Range, change: RangeChange) => void;
  onSelect: (e: TimelineEvent) => void;
  onEmptyClick: (camera: string, t: number) => void;
}

const FALLBACK_WIDTH = 800;
const DRAG_PX = 5;

type Hover =
  | { kind: 'item'; key: string; cx: number; cy: number }
  | { kind: 'time'; t: number; camera: string | null; cx: number; cy: number; x: number };

interface Drag {
  mode: 'select' | 'pan' | 'pinch';
  pointer: number;
  touch: boolean;
  x0: number;
  startRange: Range;
  moved: boolean;
  key: string | null;
  camera: string | null;
  pushed: boolean;
  pinch?: { d0: number; c0: number };
}

function useWidth(): [(el: HTMLDivElement | null) => void, number, RefObject<HTMLDivElement | null>] {
  const ref = useRef<HTMLDivElement | null>(null);
  const [width, setWidth] = useState(FALLBACK_WIDTH);
  const observer = useRef<ResizeObserver | null>(null);
  const setRef = useCallback((el: HTMLDivElement | null) => {
    observer.current?.disconnect();
    ref.current = el;
    if (!el) return;
    const measure = () => {
      const w = el.clientWidth;
      if (w > 0) setWidth(w);
    };
    measure();
    if (typeof ResizeObserver !== 'undefined') {
      observer.current = new ResizeObserver(measure);
      observer.current.observe(el);
    }
  }, []);
  useEffect(() => () => observer.current?.disconnect(), []);
  return [setRef, width, ref];
}

// ---- one camera's track -------------------------------------------------------------------------------

interface TrackProps {
  row: ChartRow;
  items: RowItem[];
  selectedId: string | null;
  timeZone: string;
  now: number;
  onItemKey: (e: ReactKeyboardEvent<HTMLButtonElement>, item: RowItem) => void;
  onItemActivate: (item: RowItem) => void;
}

const Track = memo(function Track({ row, items, selectedId, timeZone, now, onItemKey, onItemActivate }: TrackProps) {
  // One tab stop per row: the selected item if it is here, else the first.
  const focusKey = items.find((i) => i.type === 'bar' && i.event.id === selectedId)?.key ?? items[0]?.key;
  return (
    <div className="tl-track" data-camera={row.id} data-testid={`tl-track-${row.id}`} role="group" aria-label={`${row.name}: ${row.events.length} event${row.events.length === 1 ? '' : 's'}`}>
      {items.map((item) => {
        const style = { left: `${item.x}px`, width: `${item.w}px` };
        if (item.type === 'cluster') {
          return (
            <button
              key={item.key}
              type="button"
              className={`tl-bar tl-${item.colour} tl-cluster`}
              style={style}
              data-key={item.key}
              data-testid="tl-cluster"
              data-colour={item.colour}
              tabIndex={item.key === focusKey ? 0 : -1}
              aria-label={`${clusterText(item)}, at ${row.name}, ${whenText(item.from, timeZone, now, false)} to ${clockText(item.to, timeZone, false)}. Activate to zoom in.`}
              onKeyDown={(e) => onItemKey(e, item)}
              onClick={(e) => {
                if (e.detail === 0) onItemActivate(item); // keyboard; pointer clicks are handled by the tracks
              }}
            >
              {item.w >= 22 && <span className="tl-count">{item.events.length}</span>}
            </button>
          );
        }
        const selected = item.event.id === selectedId;
        return (
          <button
            key={item.key}
            type="button"
            className={`tl-bar tl-${item.colour}${item.marker ? ' tl-marker' : ''}${selected ? ' tl-selected' : ''}${item.w >= 6 ? ' tl-wide' : ''}`}
            style={style}
            data-key={item.key}
            data-testid="tl-bar"
            data-event-id={item.event.id}
            data-colour={item.colour}
            tabIndex={item.key === focusKey ? 0 : -1}
            aria-pressed={selected}
            aria-label={barLabel(item.event, row.name, timeZone, now)}
            onKeyDown={(e) => onItemKey(e, item)}
            onClick={(e) => {
              if (e.detail === 0) onItemActivate(item);
            }}
          >
            {item.marker && <BellIcon size={10} />}
          </button>
        );
      })}
    </div>
  );
});

// ---- the hover card -----------------------------------------------------------------------------------

const CARD_W = 272;

function place(cx: number, cy: number, w: number, h: number): { left: number; top: number } {
  const vw = typeof window !== 'undefined' ? window.innerWidth : 1280;
  const vh = typeof window !== 'undefined' ? window.innerHeight : 900;
  let left = cx + 16;
  if (left + w > vw - 8) left = Math.max(8, cx - 16 - w);
  let top = cy + 18;
  if (top + h > vh - 8) top = Math.max(8, cy - 18 - h);
  return { left, top };
}

function HoverCard({ item, rowName, timeZone, now, cx, cy }: { item: RowItem; rowName: string; timeZone: string; now: number; cx: number; cy: number }) {
  if (item.type === 'cluster') {
    const pos = place(cx, cy, CARD_W, 150);
    return (
      <div className="tl-card" style={{ ...pos, width: CARD_W }} data-testid="tl-hover-card" role="tooltip">
        <div className="tl-card-body">
          <strong>
            {item.events.length} events at {rowName}
          </strong>
          <div className="muted small">
            {whenText(item.from, timeZone, now, false)} – {clockText(item.to, timeZone, false)}
          </div>
          <ul className="tl-card-counts">
            {COLOURS.filter((c) => item.counts[c.id] > 0).map((c) => (
              <li key={c.id}>
                <span className={`tl-swatch tl-${c.id}`} aria-hidden="true" /> {item.counts[c.id]} {c.label.toLowerCase()}
              </li>
            ))}
          </ul>
          <div className="muted small">Click to zoom in</div>
        </div>
      </div>
    );
  }
  const e = item.event;
  const pos = place(cx, cy, CARD_W, 290);
  const colour = eventColour(e);
  const len = eventLength(e);
  return (
    <div className="tl-card" style={{ ...pos, width: CARD_W }} data-testid="tl-hover-card" role="tooltip">
      <div className="tl-card-pic">
        {e.thumb ? <img src={api.thumbUrl(e.id)} alt="" width={272} height={153} decoding="async" /> : <span className="muted">{e.kind === 'doorbell' ? <BellIcon size={28} /> : 'No picture'}</span>}
      </div>
      <div className="tl-card-body">
        <div className="tl-card-title">
          <span className={`tl-swatch tl-${colour}`} aria-hidden="true" />
          <strong>{whatText(e)}</strong> <span className="muted">at {rowName}</span>
        </div>
        {e.labels.length > 0 && <div className="small">{labelsText(e)}</div>}
        {e.labels.length === 0 && e.kind !== 'doorbell' && (
          <div className="small muted">{e.analysis === 'done' ? 'Nothing detected' : e.analysis === 'running' ? 'Being analysed' : 'Not analysed'}</div>
        )}
        <div className="small">
          {whenText(e.start, timeZone, now)}
          {len >= 1 && <span className="muted"> · {duration(len)}</span>}
        </div>
        {e.alert && <div className="small tl-card-alert">Alert: {e.title ?? 'sent'}</div>}
      </div>
    </div>
  );
}

// ---- the chart --------------------------------------------------------------------------------------

export function TimelineChart(props: TimelineChartProps) {
  const { range, timeZone, now, rows, selectedId, marker, notLoaded, overlayText, onRange, onSelect, onEmptyClick } = props;
  const [setTracksRef, width, tracksRef] = useWidth();
  const scale = useMemo(() => makeScale(range, width), [range, width]);

  const layout = useMemo(() => {
    const byKey = new Map<string, { item: RowItem; row: ChartRow }>();
    const perRow = rows.map((row) => {
      const items = layoutRow(row.events, scale, row.id, selectedId);
      for (const item of items) byKey.set(item.key, { item, row });
      return items;
    });
    return { perRow, byKey };
  }, [rows, scale, selectedId]);

  // Narrow tracks (a phone) take labels a little closer together.
  const minPx = width < 480 ? 54 : 72;
  const step = chooseStep(span(range), width, minPx);
  const ticks = useMemo(() => makeTicks(range, width, timeZone, minPx), [range, width, timeZone, minPx]);
  const segs = useMemo(() => segments(range, timeZone, step >= 86400 ? 'month' : 'day'), [range, timeZone, step]);

  // The latest values for handlers registered once (the wheel listener, window keys).
  const live = useRef({ range, scale, width, onRange, layout, rows });
  live.current = { range, scale, width, onRange, layout, rows };

  const [hover, setHover] = useState<Hover | null>(null);
  const [sel, setSel] = useState<{ a: number; b: number } | null>(null);
  const [hint, setHint] = useState(false);
  const drag = useRef<Drag | null>(null);
  const pointers = useRef(new Map<number, { x: number; y: number }>());
  const frame = useRef<number | null>(null);
  const pendingRange = useRef<{ r: Range; change: RangeChange } | null>(null);

  const localX = (clientX: number) => {
    const el = tracksRef.current;
    const left = el ? el.getBoundingClientRect().left : 0;
    return clientX - left;
  };

  /** Range changes from dragging and pinching: at most one per animation frame. */
  const scheduleRange = useCallback((r: Range, change: RangeChange) => {
    const prev = pendingRange.current;
    pendingRange.current = { r, change: { history: change.history || (prev?.change.history ?? false) } };
    if (frame.current !== null) return;
    const raf = typeof requestAnimationFrame === 'function' ? requestAnimationFrame : (fn: FrameRequestCallback) => window.setTimeout(() => fn(0), 16);
    frame.current = raf(() => {
      frame.current = null;
      const p = pendingRange.current;
      pendingRange.current = null;
      if (p) live.current.onRange(p.r, p.change);
    }) as unknown as number;
  }, []);

  const activate = useCallback(
    (item: RowItem) => {
      if (item.type === 'cluster') live.current.onRange(clusterRange(item), { history: true });
      else onSelect(item.event);
    },
    [onSelect],
  );

  // ---- keyboard ----------------------------------------------------------------------------------

  const zoomBy = useCallback((factor: number) => {
    const { range: r, onRange: set } = live.current;
    set(zoomRange(r, factor), { history: true });
  }, []);
  const panBy = useCallback((fraction: number) => {
    const { range: r, onRange: set } = live.current;
    set(panRange(r, span(r) * fraction), { history: true });
  }, []);

  const onItemKey = useCallback(
    (e: ReactKeyboardEvent<HTMLButtonElement>, _item: RowItem) => {
      const el = e.currentTarget;
      const focus = (next: Element | null | undefined) => {
        if (next instanceof HTMLElement) {
          e.preventDefault();
          e.stopPropagation();
          next.focus();
          return true;
        }
        return false;
      };
      if (e.key === 'ArrowRight' || e.key === 'ArrowLeft') {
        const next = e.key === 'ArrowRight' ? el.nextElementSibling : el.previousElementSibling;
        if (!focus(next)) {
          e.preventDefault();
          e.stopPropagation();
          panBy(e.key === 'ArrowRight' ? 0.5 : -0.5);
        }
      } else if (e.key === 'ArrowDown' || e.key === 'ArrowUp') {
        const track = el.parentElement;
        const other = e.key === 'ArrowDown' ? track?.nextElementSibling : track?.previousElementSibling;
        if (!other?.classList.contains('tl-track')) return;
        const mid = el.offsetLeft + el.offsetWidth / 2;
        let best: HTMLElement | null = null;
        let bestD = Infinity;
        for (const b of Array.from(other.querySelectorAll<HTMLElement>('.tl-bar'))) {
          const d = Math.abs(b.offsetLeft + b.offsetWidth / 2 - mid);
          if (d < bestD) {
            bestD = d;
            best = b;
          }
        }
        focus(best);
      }
    },
    [panBy],
  );

  const onTracksKey = (e: ReactKeyboardEvent<HTMLDivElement>) => {
    if (e.key === 'Escape' && drag.current) {
      cancelDrag();
      return;
    }
    if (e.altKey || e.ctrlKey || e.metaKey) return;
    if (e.key === '+' || e.key === '=') {
      e.preventDefault();
      zoomBy(0.5);
    } else if (e.key === '-' || e.key === '_') {
      e.preventDefault();
      zoomBy(2);
    } else if (e.target === e.currentTarget && (e.key === 'ArrowLeft' || e.key === 'ArrowRight')) {
      e.preventDefault();
      panBy((e.key === 'ArrowRight' ? 1 : -1) * (e.shiftKey ? 0.5 : 0.1));
    }
  };

  // Esc while dragging, wherever the focus is.
  useEffect(() => {
    if (!sel) return;
    const onKey = (e: KeyboardEvent) => {
      if (e.key === 'Escape') cancelDrag();
    };
    window.addEventListener('keydown', onKey);
    return () => window.removeEventListener('keydown', onKey);
  });

  // ---- wheel: Ctrl (or pinch on a trackpad) zooms; sideways or Shift pans; a plain wheel scrolls the page --------

  useEffect(() => {
    const el = tracksRef.current;
    if (!el) return;
    let lastWheel = 0;
    let hintTimer: number | undefined;
    const onWheel = (e: WheelEvent) => {
      const { range: r, scale: s, width: w } = live.current;
      const unit = e.deltaMode === 1 ? 16 : e.deltaMode === 2 ? w : 1;
      const t = Date.now();
      const history = t - lastWheel > 800;
      if (e.ctrlKey || e.metaKey) {
        e.preventDefault();
        lastWheel = t;
        const factor = Math.exp(Math.max(-60, Math.min(60, e.deltaY * unit)) * 0.006);
        scheduleRange(zoomRange(r, factor, s.t(localX(e.clientX))), { history });
        return;
      }
      const sideways = Math.abs(e.deltaX) > Math.abs(e.deltaY) ? e.deltaX : e.shiftKey ? e.deltaY : 0;
      if (sideways) {
        e.preventDefault();
        lastWheel = t;
        scheduleRange(panRange(r, (sideways * unit * span(r)) / w), { history });
        return;
      }
      setHint(true);
      window.clearTimeout(hintTimer);
      hintTimer = window.setTimeout(() => setHint(false), 1600);
    };
    el.addEventListener('wheel', onWheel, { passive: false });
    return () => {
      el.removeEventListener('wheel', onWheel);
      window.clearTimeout(hintTimer);
    };
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [scheduleRange]);

  // ---- pointer: drag selects and zooms, Shift/middle drag pans, two fingers pan and pinch ------------------

  function cancelDrag() {
    const d = drag.current;
    drag.current = null;
    setSel(null);
    if (d) {
      try {
        tracksRef.current?.releasePointerCapture?.(d.pointer);
      } catch {
        // already released
      }
    }
  }

  const pinchState = () => {
    const pts = Array.from(pointers.current.values());
    const a = pts[0]!;
    const b = pts[1]!;
    return { d: Math.max(20, Math.abs(a.x - b.x)), c: localX((a.x + b.x) / 2) };
  };

  const onPointerDown = (e: ReactPointerEvent<HTMLDivElement>) => {
    if (e.pointerType === 'mouse' && e.button !== 0 && e.button !== 1) return;
    pointers.current.set(e.pointerId, { x: e.clientX, y: e.clientY });
    const touch = e.pointerType === 'touch';
    if (touch && pointers.current.size === 2) {
      const p = pinchState();
      drag.current = { mode: 'pinch', pointer: e.pointerId, touch, x0: p.c, startRange: range, moved: true, key: null, camera: null, pushed: false, pinch: { d0: p.d, c0: p.c } };
      setSel(null);
      return;
    }
    if (pointers.current.size > 1) return;
    const target = e.target as Element;
    const keyEl = target.closest<HTMLElement>('[data-key]');
    const camEl = target.closest<HTMLElement>('[data-camera]');
    const pan = e.button === 1 || (e.button === 0 && e.shiftKey);
    if (e.button === 1) e.preventDefault(); // no auto-scroll
    drag.current = {
      mode: pan ? 'pan' : 'select',
      pointer: e.pointerId,
      touch,
      x0: localX(e.clientX),
      startRange: range,
      moved: false,
      key: keyEl?.dataset.key ?? null,
      camera: camEl?.dataset.camera ?? null,
      pushed: false,
    };
    try {
      e.currentTarget.setPointerCapture?.(e.pointerId);
    } catch {
      // not supported here
    }
    setHover(null);
  };

  const updateHover = (e: ReactPointerEvent<HTMLDivElement>) => {
    const target = e.target as Element;
    const keyEl = target.closest<HTMLElement>('[data-key]');
    if (keyEl?.dataset.key) {
      setHover({ kind: 'item', key: keyEl.dataset.key, cx: e.clientX, cy: e.clientY });
      return;
    }
    const x = localX(e.clientX);
    if (x < 0 || x > width) {
      setHover(null);
      return;
    }
    const camEl = target.closest<HTMLElement>('[data-camera]');
    setHover({ kind: 'time', t: scale.t(x), camera: camEl?.dataset.camera ?? null, cx: e.clientX, cy: e.clientY, x });
  };

  const onPointerMove = (e: ReactPointerEvent<HTMLDivElement>) => {
    if (pointers.current.has(e.pointerId)) pointers.current.set(e.pointerId, { x: e.clientX, y: e.clientY });
    const d = drag.current;
    if (!d) {
      if (e.pointerType === 'mouse') updateHover(e);
      return;
    }
    if (d.mode === 'pinch') {
      if (pointers.current.size < 2 || !d.pinch) return;
      const p = pinchState();
      const s0 = span(d.startRange);
      const anchor = d.startRange.from + (d.pinch.c0 / width) * s0;
      const want = s0 * (d.pinch.d0 / p.d);
      const zoomed = zoomRange(d.startRange, want / s0, anchor);
      const shift = -((p.c - d.pinch.c0) / width) * span(zoomed);
      scheduleRange(panRange(zoomed, shift), { history: !d.pushed });
      d.pushed = true;
      return;
    }
    if (e.pointerId !== d.pointer) return;
    const x = localX(e.clientX);
    const dx = x - d.x0;
    if (!d.moved && Math.abs(dx) < DRAG_PX) return;
    d.moved = true;
    if (d.mode === 'pan') {
      scheduleRange(panRange(d.startRange, (-dx * span(d.startRange)) / width), { history: !d.pushed });
      d.pushed = true;
    } else {
      setSel({ a: Math.max(0, Math.min(width, d.x0)), b: Math.max(0, Math.min(width, x)) });
    }
  };

  const finishClick = (d: Drag) => {
    const found = d.key ? layout.byKey.get(d.key) : undefined;
    if (found) {
      activate(found.item);
      return;
    }
    if (!d.camera) return;
    const row = rows.find((r) => r.id === d.camera);
    const t = scale.t(d.x0);
    const near = row ? nearestEvent(row.events, t, scale, d.touch ? 16 : 10) : null;
    if (near) onSelect(near);
    else onEmptyClick(d.camera, t);
  };

  const onPointerUp = (e: ReactPointerEvent<HTMLDivElement>) => {
    pointers.current.delete(e.pointerId);
    const d = drag.current;
    if (!d) return;
    if (d.mode === 'pinch') {
      if (pointers.current.size < 2) drag.current = null;
      return;
    }
    if (e.pointerId !== d.pointer) return;
    drag.current = null;
    try {
      e.currentTarget.releasePointerCapture?.(e.pointerId);
    } catch {
      // already released
    }
    if (d.mode === 'select') {
      setSel(null);
      if (!d.moved) {
        finishClick(d);
        return;
      }
      const x = Math.max(0, Math.min(width, localX(e.clientX)));
      if (Math.abs(x - d.x0) < DRAG_PX) return;
      const t0 = scale.t(Math.min(x, d.x0));
      const t1 = scale.t(Math.max(x, d.x0));
      onRange({ from: t0, to: t1 }, { history: true });
    }
  };

  const onPointerCancel = (e: ReactPointerEvent<HTMLDivElement>) => {
    pointers.current.delete(e.pointerId);
    if (drag.current && (drag.current.pointer === e.pointerId || drag.current.mode === 'pinch')) {
      drag.current = null;
      setSel(null);
    }
  };

  const onDoubleClick = (e: ReactMouseEvent<HTMLDivElement>) => {
    onRange(zoomRange(range, 2, scale.t(localX(e.clientX))), { history: true });
  };

  // ---- drawing ------------------------------------------------------------------------------------

  // While following now, "now" is the right edge: keep the line just inside it (and allow the clock a little slack).
  const nowSlack = Math.max(30, span(range) * 0.01);
  const nowX = now >= range.from && now <= range.to + nowSlack ? Math.min(width - 2, scale.x(now)) : null;
  const hovered = hover?.kind === 'item' ? layout.byKey.get(hover.key) : undefined;
  const markerX = marker && marker.t >= range.from && marker.t <= range.to ? scale.x(marker.t) : null;
  const shade = notLoaded && notLoaded.to > range.from && notLoaded.from < range.to
    ? { left: Math.max(0, scale.x(notLoaded.from)), right: Math.min(width, scale.x(notLoaded.to)) }
    : null;
  const selFrom = sel ? Math.min(sel.a, sel.b) : 0;
  const selTo = sel ? Math.max(sel.a, sel.b) : 0;

  return (
    <div className="tl-chart" data-testid="timeline-chart">
      <div className="tl-names" aria-hidden="true">
        <div className="tl-axis-space" />
        {rows.map((row) => (
          <div key={row.id} className="tl-name" title={row.name}>
            <span className="tl-name-text">{row.name}</span>
            <span className="tl-name-count" data-testid={`tl-count-${row.id}`}>
              {row.events.length}
            </span>
          </div>
        ))}
      </div>
      <div
        ref={setTracksRef}
        className={`tl-tracks${sel ? ' tl-selecting' : ''}`}
        data-testid="tl-tracks"
        tabIndex={0}
        role="group"
        aria-label="Timeline. Drag to zoom into a time; arrow keys move along, plus and minus zoom; Tab to the bars, Enter shows one."
        onPointerDown={onPointerDown}
        onPointerMove={onPointerMove}
        onPointerUp={onPointerUp}
        onPointerCancel={onPointerCancel}
        onPointerLeave={() => setHover(null)}
        onDoubleClick={onDoubleClick}
        onMouseDown={(e) => {
          if (e.button === 1) e.preventDefault(); // middle-drag pans; no auto-scroll
        }}
        onKeyDown={onTracksKey}
        onContextMenu={(e) => {
          if (drag.current) e.preventDefault();
        }}
      >
        <div className="tl-axis" aria-hidden="true">
          <div className="tl-dates">
            {segs.map((s, i) => {
              const x = scale.x(s.t);
              const next = segs[i + 1];
              const room = (next ? scale.x(next.t) : width) - x;
              if (room < 44) return null; // too little of that day in view for its date
              return (
                <span key={s.t} className="tl-date" style={{ left: `${x}px`, maxWidth: `${Math.max(0, room - 6)}px` }}>
                  {s.label}
                </span>
              );
            })}
          </div>
          <div className="tl-times">
            {ticks.map((t) => {
              const x = scale.x(t.t);
              const edge = x < 24 ? ' tl-tick-start' : x > width - 24 ? ' tl-tick-end' : '';
              return (
                <span key={t.t} className={`tl-tick${t.major ? ' tl-tick-major' : ''}${edge}`} style={{ left: `${x}px` }}>
                  {t.label}
                </span>
              );
            })}
          </div>
        </div>
        <div className="tl-rows">
          <div className="tl-grid" aria-hidden="true">
            {ticks.map((t) => (
              <span key={t.t} className={`tl-gridline${t.major ? ' tl-gridline-major' : ''}`} style={{ left: `${scale.x(t.t)}px` }} />
            ))}
            {segs.slice(1).map((s) => (
              <span key={`d${s.t}`} className="tl-gridline tl-gridline-major" style={{ left: `${scale.x(s.t)}px` }} />
            ))}
          </div>
          {shade && (
            <div className="tl-notloaded" style={{ left: `${shade.left}px`, width: `${Math.max(0, shade.right - shade.left)}px` }} data-testid="tl-not-loaded">
              <span>Not loaded: zoom in</span>
            </div>
          )}
          {rows.map((row, i) => (
            <Track
              key={row.id}
              row={row}
              items={layout.perRow[i]!}
              selectedId={selectedId}
              timeZone={timeZone}
              now={now}
              onItemKey={onItemKey}
              onItemActivate={activate}
            />
          ))}
          {nowX !== null && (
            <div className="tl-now" style={{ left: `${nowX}px` }} aria-hidden="true">
              <span>now</span>
            </div>
          )}
          {markerX !== null && <div className="tl-marker-line" style={{ left: `${markerX}px` }} aria-hidden="true" data-testid="tl-time-marker" />}
          {hover?.kind === 'time' && !sel && <div className="tl-cursor" style={{ left: `${hover.x}px` }} aria-hidden="true" />}
          {sel && (
            <div className="tl-selection" style={{ left: `${selFrom}px`, width: `${selTo - selFrom}px` }} data-testid="tl-selection" aria-hidden="true">
              <span className="tl-selection-from">{clockText(scale.t(selFrom), timeZone, span(range) < 3600)}</span>
              <span className="tl-selection-to">{clockText(scale.t(selTo), timeZone, span(range) < 3600)}</span>
            </div>
          )}
          {overlayText && rows.length > 0 && <div className="tl-overlay-text">{overlayText}</div>}
        </div>
        {hint && <div className="tl-hint" role="status">Ctrl + wheel (or pinch) zooms · Shift + wheel moves along</div>}
      </div>
      {hovered && hover?.kind === 'item' && (
        <HoverCard item={hovered.item} rowName={hovered.row.name} timeZone={timeZone} now={now} cx={hover.cx} cy={hover.cy} />
      )}
      {hover?.kind === 'time' && !sel && (
        <div className="tl-timetip" style={place(hover.cx, hover.cy, 190, 40)} role="tooltip" data-testid="tl-time-tip">
          {dayText(hover.t, timeZone)} {clockText(hover.t, timeZone)}
          {hover.camera && <span className="muted"> · {rows.find((r) => r.id === hover.camera)?.name}</span>}
        </div>
      )}
    </div>
  );
}
