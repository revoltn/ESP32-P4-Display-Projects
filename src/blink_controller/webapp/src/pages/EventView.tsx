import { useEffect, useRef, useState } from 'react';
import { Link, useLocation, useNavigate, useParams } from 'react-router';
import { ApiError } from '../api/client';
import { api, describeError } from '../api/endpoints';
import type { HubEvent } from '../api/types';
import { AdminOnly, Can } from '../components/Layout';
import { Badge, CopyButton, Dialog, Dl, ErrorNotice, Loading, Notice, useConfirm } from '../components/ui';
import { deliveryText, labelText, notificationSummary, parseAnalysis, skippedText } from '../lib/alerts';
import { setReviewed } from '../lib/offline/actions';
import { bytes, kindText } from '../lib/format';
import { duration, formatEventTime, formatTs } from '../lib/time';
import { useCameras } from '../state/cameras';
import { useLive } from '../state/live';
import { useOffline } from '../state/offline';
import { useSession } from '../state/session';
import { useResource } from '../state/useResource';

/** The clip player (HTTP Range). Also used by the Timeline page's detail panel, which starts it at once. */
export function Player({ ev, autoPlay = false }: { ev: HubEvent; autoPlay?: boolean }) {
  const [failed, setFailed] = useState(false);
  const { offline } = useOffline();
  if (!ev.clip) return <p className="empty">This event has no clip.</p>;
  if (offline) {
    return (
      <p className="empty" data-testid="clip-offline">
        The clip plays from the hub, which cannot be reached now. Try again when you are back online.
      </p>
    );
  }
  const poster = ev.stills[0] ? api.stillUrl(ev.stills[0].id, { w: 960, h: 540, fit: 'contain', fmt: 'webp' }) : undefined;
  return (
    <div className="player">
      <video
        key={ev.id}
        controls
        playsInline
        autoPlay={autoPlay}
        preload={autoPlay ? 'auto' : 'metadata'}
        poster={poster}
        src={api.clipUrl(ev.id)}
        onError={() => setFailed(true)}
        data-testid="clip"
      />
      {failed && (
        <Notice kind="warn">
          This browser cannot play the clip. Use “Download clip” and play it on the computer.
        </Notice>
      )}
    </div>
  );
}

function Stills({ ev }: { ev: HubEvent }) {
  const [open, setOpen] = useState<string | null>(null);
  if (ev.stills.length === 0) return <p className="muted">No stills yet.</p>;
  return (
    <>
      <ul className="stills" aria-label="Stills">
        {ev.stills.map((s, i) => (
          <li key={s.id}>
            <button type="button" className="still-btn" onClick={() => setOpen(s.id)} aria-label={`Show still ${i + 1}`}>
              <img src={api.stillUrl(s.id, { w: 320, h: 180, fit: 'cover', fmt: 'webp' })} alt="" width={160} height={90} loading="lazy" />
              {s.t_s !== null && <span className="still-time">{s.t_s.toFixed(1)} s</span>}
            </button>
          </li>
        ))}
      </ul>
      <Dialog
        open={open !== null}
        title="Still"
        onClose={() => setOpen(null)}
        actions={
          <>
            {open && (
              <a className="btn" href={api.stillUrl(open)} target="_blank" rel="noreferrer">
                Full size
              </a>
            )}
            <button type="button" className="btn" onClick={() => setOpen(null)}>
              Close
            </button>
          </>
        }
      >
        {open && <img className="still-large" src={api.stillUrl(open, { w: 1280, fmt: 'webp' })} alt="Still from the clip" />}
      </Dialog>
    </>
  );
}

/** The best picture with a box round each thing the detector counted (the hub stores them as fractions). */
export function SeenPicture({ ev }: { ev: HubEvent }) {
  const analysis = parseAnalysis(ev.analysis);
  const best = ev.stills.find((s) => s.role === 'best');
  if (!best) return null;
  return (
    <div className="seen-box" data-testid="seen-picture">
      <img src={api.stillUrl(best.id, { w: 960, fmt: 'webp' })} alt="The picture where the detector was most sure" />
      {analysis.boxes.map((b, i) => (
        <span
          key={i}
          className="seen-rect"
          data-testid="seen-box"
          style={{ left: `${b.box[0] * 100}%`, top: `${b.box[1] * 100}%`, width: `${b.box[2] * 100}%`, height: `${b.box[3] * 100}%` }}
        >
          <span>
            {b.label} {Math.round(b.score * 100)}%
          </span>
        </span>
      ))}
    </div>
  );
}

function Seen({ ev }: { ev: HubEvent }) {
  const analysis = parseAnalysis(ev.analysis);
  const labels = ev.labels ?? [];
  let line: string;
  if (analysis.state === 'skipped') line = `Not analysed: ${skippedText(analysis.skipped)}.`;
  else if (analysis.state === 'running') line = 'The detector is looking at this clip now.';
  else if (analysis.state === 'none') line = 'Not analysed.';
  else if (labels.length === 0) line = 'The detector found no person, vehicle or animal.';
  else line = 'The detector found:';
  return (
    <section className="card" aria-labelledby="seen-title" data-testid="seen">
      <h2 id="seen-title">What was seen</h2>
      <p>
        {line}{' '}
        {labels.map((l) => (
          <Badge key={l.label} tone="info" title={`${Math.round(l.score * 100)} % sure, in ${l.frames} picture${l.frames === 1 ? '' : 's'}`}>
            {labelText(l.label)} {Math.round(l.score * 100)}%
          </Badge>
        ))}
      </p>
      {analysis.partial && <p className="muted small">The detector ran out of time, so it looked at only part of the clip.</p>}
      <SeenPicture ev={ev} />
    </section>
  );
}

/** "Why was I not told": what each alert rule did with this event, including why it held back. */
export function AlertRecords({ ev, timeZone }: { ev: HubEvent; timeZone: string }) {
  const list = ev.notifications ?? [];
  return (
    <section className="card" aria-labelledby="alerts-title" data-testid="alert-records">
      <h2 id="alerts-title">Alerts</h2>
      {list.length === 0 ? (
        <p>
          No alert rule matched this event, so nobody was told.
          {parseAnalysis(ev.analysis).state === 'skipped' && ' Rules that look for a person, vehicle or animal cannot match while the detector is not working.'}
        </p>
      ) : (
        <ul className="alert-records">
          {list.map((n, i) => (
            <li key={`${n.rule}-${i}`} className={n.fired ? 'fired' : 'held'} data-testid="alert-record">
              <strong>{n.title}</strong>
              <div>
                {notificationSummary(n)}
                <span className="muted"> · rule {n.rule} · {formatTs(n.at, timeZone)}</span>
              </div>
              {n.deliveries.length > 0 && (
                <ul className="plain">
                  {n.deliveries.map((d) => (
                    <li key={d.target}>{deliveryText(d)}</li>
                  ))}
                </ul>
              )}
            </li>
          ))}
        </ul>
      )}
    </section>
  );
}

export function EventView() {
  const { id = '' } = useParams();
  const { me, timeZone } = useSession();
  const location = useLocation();
  const navigate = useNavigate();
  const back = (location.state as { back?: string } | null)?.back ?? '/events';
  const { nameOf } = useCameras();
  const ev = useResource((signal) => api.event(id, signal), [id]);
  const [gone, setGone] = useState(false);
  const [busy, setBusy] = useState(false);
  const [actionError, setActionError] = useState<unknown>(null);
  const confirm = useConfirm();

  useLive((signal) => {
    if (signal.t === 'event_updated' && signal.event === id) {
      if (signal.change === 'deleted') setGone(true);
      else ev.reload(true);
    } else if (signal.t === 'resync') {
      ev.reload(true);
    }
  });

  // Opening an event marks it reviewed for the signed-in user, once per visit. "Mark as new"
  // undoes that and is not overridden while the page stays open.
  const autoReviewed = useRef<string | null>(null);
  const loaded = ev.data;
  useEffect(() => {
    if (!loaded || loaded.id !== id || loaded.kind === 'system' || autoReviewed.current === id) return;
    autoReviewed.current = id;
    if (loaded.reviewed_by.includes(me.user)) return;
    // Offline too: kept in the outbox and sent when the hub is back (lib/offline/actions.ts).
    setReviewed(loaded, true, me.user).then(
      (r) => ev.set(r.event),
      (err: unknown) => setActionError(err),
    );
  }, [loaded, id, me.user, ev]);

  const patch = async (body: { reviewed?: boolean; pinned?: boolean }) => {
    setBusy(true);
    setActionError(null);
    try {
      if (body.reviewed !== undefined && body.pinned === undefined && ev.data) ev.set((await setReviewed(ev.data, body.reviewed, me.user)).event);
      else ev.set(await api.patchEvent(id, body));
    } catch (err) {
      setActionError(err);
    } finally {
      setBusy(false);
    }
  };

  const remove = () =>
    confirm.ask(
      'Delete this event?',
      'The clip and its stills are removed from the share. This cannot be undone.',
      'Delete',
      async () => {
        setBusy(true);
        try {
          await api.deleteEvent(id);
          navigate(back, { replace: true });
        } catch (err) {
          setActionError(err);
          setBusy(false);
        }
      },
    );

  const backLink = (
    <Link to={back} className="back">
      ← Events
    </Link>
  );

  if (gone || (ev.error instanceof ApiError && ev.error.status === 404)) {
    return (
      <section>
        {backLink}
        <Notice kind="info" title={gone ? 'This event was deleted.' : 'This event is not here.'}>
          {gone ? 'Its clip and stills are no longer on the share.' : 'It was deleted, or the address is wrong.'}
        </Notice>
      </section>
    );
  }
  if (ev.error && !ev.data) return <section>{backLink}<ErrorNotice error={ev.error} retry={() => ev.reload(false)} what="the event" /></section>;
  if (!ev.data) return <Loading what="the event" />;

  const e = ev.data;
  const system = e.kind === 'system';
  const mine = e.reviewed_by.includes(me.user);
  const clip = e.clip;
  return (
    <section className="event-view">
      {backLink}
      <div className="page-head">
        <h1>
          {system ? 'Hub event' : nameOf(e.camera_id)} <Badge tone={system ? 'neutral' : 'info'}>{kindText(e.kind)}</Badge>
        </h1>
        <span className="muted" data-testid="event-when">
          {formatEventTime(e, timeZone, 'long')}
        </span>
      </div>
      {actionError ? <Notice kind="error" onClose={() => setActionError(null)}>{describeError(actionError)}</Notice> : null}

      {!system && (
        <div className="event-media">
          <Player ev={e} />
          <Stills ev={e} />
        </div>
      )}
      {system && e.message && <p className="lead">{e.message}</p>}
      {!system && <Seen ev={e} />}
      {!system && <AlertRecords ev={e} timeZone={timeZone} />}

      <div className="actions">
        {clip && (
          <a className="btn" href={api.clipUrl(e.id, true)} download>
            Download clip
          </a>
        )}
        {!system && (
          <button
            type="button"
            className="btn"
            disabled={busy}
            onClick={() => patch({ reviewed: !mine })}
            title={mine ? 'Opening an event marks it reviewed. Mark it as new to count it among the new events again.' : undefined}
            data-testid="review"
          >
            {mine ? 'Mark as new' : 'Mark reviewed'}
          </button>
        )}
        <Can what="pin">
          {!system && (
            <button type="button" className="btn" disabled={busy} onClick={() => patch({ pinned: !e.pinned })} data-testid="pin">
              {e.pinned ? 'Unpin' : 'Pin'}
            </button>
          )}
        </Can>
        <AdminOnly>
          <button type="button" className="btn btn-danger" disabled={busy} onClick={remove} data-testid="delete">
            Delete
          </button>
        </AdminOnly>
      </div>

      <Dl
        items={[
          ['Camera', system ? null : nameOf(e.camera_id)],
          ['Started', formatEventTime(e, timeZone, 'long')],
          ['Length', clip?.duration_s ? duration(clip.duration_s) : null],
          ['Size', clip?.bytes ? bytes(clip.bytes) : null],
          ['Picture', clip?.width && clip.height ? `${clip.width} × ${clip.height}${clip.codec ? `, ${clip.codec}` : ''}` : null],
          ['Sound', clip ? (clip.has_audio ? 'Yes' : 'No') : null],
          ['Reviewed', system ? null : e.reviewed_by.length ? `Yes, by ${(e.reviewed_by_names ?? e.reviewed_by).join(', ')}` : 'Not yet'],
          ['Pinned', system ? null : e.pinned ? 'Yes: kept until unpinned' : 'No'],
          ['Kept until', !system && !e.pinned && e.retain_until ? `about ${e.retain_until}` : null],
          [
            'File on the share',
            clip ? (
              <span className="path">
                <code>{clip.network_path ?? clip.path}</code> <CopyButton text={clip.network_path ?? clip.path} />
              </span>
            ) : null,
          ],
          ['Code', system ? e.code : null],
        ]}
      />
      {system && Object.keys(e.data).length > 0 && (
        <details>
          <summary>Details</summary>
          <pre className="json">{JSON.stringify(e.data, null, 2)}</pre>
        </details>
      )}
      {confirm.dialog}
    </section>
  );
}
