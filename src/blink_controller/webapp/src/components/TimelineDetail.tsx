// The Timeline page's detail panel (a bottom sheet on a phone): the selected event's large still with the
// detector's boxes, the facts, Play (the event page's own player, inline), "Open event", and earlier / later
// on this camera and on all cameras. With no event selected after a click on an empty time, it says what is near.

import { useEffect, useState } from 'react';
import { Link, useLocation } from 'react-router';
import { ApiError } from '../api/client';
import { api } from '../api/endpoints';
import type { HubEvent, TimelineEvent } from '../api/types';
import { labelText, notificationSummary } from '../lib/alerts';
import { duration, formatEventTime } from '../lib/time';
import { COLOURS, dayText, clockText, eventColour, fromHubEvent, whatText, whenText } from '../lib/timeline';
import { Player, SeenPicture } from '../pages/EventView';
import { useLive } from '../state/live';
import { useResource } from '../state/useResource';
import { BellIcon } from './BellIcon';
import { Badge, Dl, ErrorNotice, Loading } from './ui';

export type NavDir = -1 | 1;

export interface DetailProps {
  selectedId: string | null;
  /** The clicked time when no event was there, with the nearest events on that row. */
  marker: { camera: string; t: number; before: TimelineEvent | null; after: TimelineEvent | null } | null;
  nameOf: (id: string | null) => string;
  timeZone: string;
  now: number;
  onClose: () => void;
  onNav: (dir: NavDir, sameCamera: boolean) => void;
  onPick: (e: TimelineEvent) => void;
  /** The full event once loaded (for the timeline row of an event outside the loaded range). */
  onLoaded: (e: TimelineEvent | null) => void;
  navBusy: boolean;
  note: string | null;
}

function Picture({ ev, onPlay }: { ev: HubEvent; onPlay: (() => void) | null }) {
  const best = ev.stills.find((s) => s.role === 'best');
  let pic;
  if (best) pic = <SeenPicture ev={ev} />;
  else if (ev.stills[0]) pic = <img className="tl-detail-img" src={api.stillUrl(ev.stills[0].id, { w: 960, fmt: 'webp' })} alt="A still from the clip" />;
  else if (ev.thumb_url) pic = <img className="tl-detail-img" src={api.thumbUrl(ev.id)} alt="The event's thumbnail" />;
  else
    pic = (
      <div className="tl-detail-nopic muted">
        {ev.kind === 'doorbell' ? <BellIcon size={40} /> : null}
        <span>{ev.kind === 'doorbell' ? 'A doorbell press has no picture of its own; its clip arrives as the next event.' : 'No picture for this event yet.'}</span>
      </div>
    );
  return (
    <div className="tl-detail-pic">
      {pic}
      {onPlay && (
        <button type="button" className="tl-play-over" onClick={onPlay} aria-label="Play the clip" data-testid="tl-play-over">
          <span aria-hidden="true">▶</span>
        </button>
      )}
    </div>
  );
}

function Selected({ id, props }: { id: string; props: DetailProps }) {
  const { nameOf, timeZone, onClose, onNav, onLoaded, navBusy, note } = props;
  const location = useLocation();
  const res = useResource((signal) => api.event(id, signal), [id]);
  const [playing, setPlaying] = useState(false);
  useLive((signal) => {
    if (signal.t === 'event_updated' && signal.event === id && signal.change !== 'deleted') res.reload(true);
    else if (signal.t === 'resync') res.reload(true);
  });
  const ev = res.data && res.data.id === id ? res.data : null;
  useEffect(() => {
    onLoaded(ev ? fromHubEvent(ev) : null);
  }, [ev, onLoaded]);

  const head = (
    <div className="tl-detail-head">
      <h2 id="tl-detail-title">{ev ? nameOf(ev.camera_id) : 'Event'}</h2>
      <button type="button" className="btn-plain tl-detail-close" onClick={onClose} aria-label="Close the details">
        ×
      </button>
    </div>
  );
  if (res.error && !ev) {
    const gone = res.error instanceof ApiError && res.error.status === 404;
    return (
      <>
        {head}
        {gone ? <p className="muted">This event is no longer on the hub.</p> : <ErrorNotice error={res.error} retry={() => res.reload(false)} what="the event" />}
      </>
    );
  }
  if (!ev) return <>{head}<Loading what="the event" /></>;

  const row = fromHubEvent(ev);
  const colour = row ? eventColour(row) : 'grey';
  const len = row ? row.end - row.start : 0;
  const fired = (ev.notifications ?? []).filter((n) => n.fired);
  const held = (ev.notifications ?? []).filter((n) => !n.fired);
  const back = `${location.pathname}${location.search}`;
  return (
    <>
      {head}
      <p className="tl-detail-what">
        <span className={`tl-swatch tl-${colour}`} aria-hidden="true" /> <strong>{row ? whatText(row) : ev.kind}</strong>
        <span className="muted"> · {COLOURS.find((c) => c.id === colour)?.label}</span>
      </p>
      <div className="tl-detail-cols">
        <div className="tl-detail-media">
          {playing ? (
            <div className="tl-detail-player" data-testid="tl-player">
              <Player ev={ev} autoPlay />
            </div>
          ) : (
            <Picture ev={ev} onPlay={ev.clip ? () => setPlaying(true) : null} />
          )}
          <div className="actions tl-detail-actions">
            {ev.clip &&
              (playing ? (
                <button type="button" className="btn" onClick={() => setPlaying(false)}>
                  Show the picture
                </button>
              ) : (
                <button type="button" className="btn btn-primary" onClick={() => setPlaying(true)} data-testid="tl-play">
                  ▶ Play
                </button>
              ))}
            <Link className="btn" to={`/events/${encodeURIComponent(ev.id)}`} state={{ back }} data-testid="tl-open-event">
              Open event
            </Link>
          </div>
        </div>
        <div className="tl-detail-facts">
          <Dl
            items={[
              ['When', formatEventTime(ev, timeZone, 'long')],
              ['Length', len >= 1 ? duration(len) : ev.kind === 'doorbell' ? 'A press' : null],
              [
                'What was seen',
                (ev.labels ?? []).length ? (
                  <span className="tl-labels">
                    {[...(ev.labels ?? [])].sort((a, b) => b.score - a.score).map((l) => (
                      <Badge key={l.label} tone="info">
                        {labelText(l.label)} {Math.round(l.score * 100)}%
                      </Badge>
                    ))}
                  </span>
                ) : ev.kind === 'doorbell' ? (
                  'Doorbell press'
                ) : row?.analysis === 'done' ? (
                  'Nothing detected'
                ) : (
                  'Not analysed'
                ),
              ],
              ['Alert', fired.length ? fired.map((n) => n.title).join('; ') : held.length ? notificationSummary(held[0]!) : 'No alert rule matched'],
            ]}
          />
          <div className="tl-detail-nav" role="group" aria-label="Earlier and later events">
            <span className="muted small">{nameOf(ev.camera_id)}</span>
            <button type="button" className="btn btn-small" disabled={navBusy} onClick={() => onNav(-1, true)} data-testid="tl-prev-camera">
              ← Earlier
            </button>
            <button type="button" className="btn btn-small" disabled={navBusy} onClick={() => onNav(1, true)} data-testid="tl-next-camera">
              Later →
            </button>
            <span className="muted small tl-detail-nav-all">All cameras</span>
            <button type="button" className="btn btn-small" disabled={navBusy} onClick={() => onNav(-1, false)} data-testid="tl-prev-all">
              ← Earlier
            </button>
            <button type="button" className="btn btn-small" disabled={navBusy} onClick={() => onNav(1, false)} data-testid="tl-next-all">
              Later →
            </button>
          </div>
          {note && <p className="muted small" role="status">{note}</p>}
        </div>
      </div>
    </>
  );
}

function EmptyTime({ props }: { props: DetailProps }) {
  const { marker, nameOf, timeZone, now, onClose, onPick } = props;
  if (!marker) return null;
  const near = (e: TimelineEvent, dir: 'before' | 'after') => {
    const gap = Math.abs(e.start - marker.t);
    return (
      <button type="button" className="btn btn-small" onClick={() => onPick(e)} data-testid={`tl-near-${dir}`}>
        {dir === 'before' ? '← ' : ''}
        {whatText(e)} {whenText(e.start, timeZone, now, false)} ({duration(gap)} {dir === 'before' ? 'earlier' : 'later'})
        {dir === 'after' ? ' →' : ''}
      </button>
    );
  };
  return (
    <>
      <div className="tl-detail-head">
        <h2 id="tl-detail-title">
          {dayText(marker.t, timeZone)} {clockText(marker.t, timeZone)}
        </h2>
        <button type="button" className="btn-plain tl-detail-close" onClick={onClose} aria-label="Close">
          ×
        </button>
      </div>
      <p data-testid="tl-empty-time">
        Nothing on {nameOf(marker.camera)} at this time{marker.before || marker.after ? '. Nearest:' : ' in the loaded range.'}
      </p>
      <div className="actions">
        {marker.before && near(marker.before, 'before')}
        {marker.after && near(marker.after, 'after')}
      </div>
    </>
  );
}

export function TimelineDetail(props: DetailProps) {
  const open = props.selectedId !== null || props.marker !== null;
  // Esc closes the sheet (the timeline's own Esc cancels a drag first).
  useEffect(() => {
    if (!open) return;
    const onKey = (e: KeyboardEvent) => {
      if (e.key === 'Escape' && !(e.target instanceof HTMLElement && e.target.closest('.tl-tracks'))) props.onClose();
    };
    window.addEventListener('keydown', onKey);
    return () => window.removeEventListener('keydown', onKey);
  });
  if (!open) {
    return (
      <aside className="tl-detail tl-detail-idle" aria-label="Event details">
        <p className="muted">Click a bar to see its picture and play its clip. Hover over one for a preview.</p>
      </aside>
    );
  }
  return (
    <aside className="tl-detail tl-detail-open" aria-labelledby="tl-detail-title" data-testid="tl-detail">
      {props.selectedId ? <Selected key={props.selectedId} id={props.selectedId} props={props} /> : <EmptyTime props={props} />}
    </aside>
  );
}
