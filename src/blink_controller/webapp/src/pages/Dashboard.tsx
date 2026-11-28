import { useState } from 'react';
import { Link } from 'react-router';
import { api, describeError, type SnapshotOutcome } from '../api/endpoints';
import type { PlayerFactory } from '../api/liveView';
import type { BlinkState, Camera } from '../api/types';
import { BellIcon } from '../components/BellIcon';
import { LiveView } from '../components/LiveView';
import { Badge, ErrorNotice, Loading, Notice } from '../components/ui';
import { pillText, shortAge, type Highlight } from '../lib/alerts';
import { ago, formatTs } from '../lib/time';
import { useAlerts, useHighlight } from '../state/alerts';
import { useLive } from '../state/live';
import { useSession } from '../state/session';
import { useDebounced, useResource } from '../state/useResource';

/** Widths the tiles ask the hub for; 16:9, cropped to fill (fit=cover). */
export const TILE_WIDTHS = [320, 480, 640, 960, 1280];
export const TILE_SIZES = '(max-width: 640px) calc(100vw - 32px), (max-width: 1100px) calc(50vw - 40px), 400px';

export function tileSrc(cameraId: string, width: number, etag: string | null): string {
  return api.cameraStillUrl(cameraId, { w: width, h: Math.round((width * 9) / 16), fit: 'cover', fmt: 'webp', v: etag });
}

export function snapshotMessage(outcome: SnapshotOutcome): { tone: 'ok' | 'info' | 'warn'; text: string } {
  switch (outcome.kind) {
    case 'requested':
      return { tone: 'ok', text: 'Snapshot asked for. The picture changes when it arrives.' };
    case 'cached':
      return {
        tone: 'info',
        text: `A snapshot was asked for moments ago. Try again in ${Math.max(1, outcome.retryAfterS)} s.`,
      };
    case 'unavailable':
      return { tone: 'info', text: unavailableText(outcome.blink) };
  }
}

function unavailableText(blink: BlinkState | null): string {
  switch (blink) {
    case 'needs_login':
      return 'Snapshots need a Blink sign-in. An admin can sign in on the System page.';
    case 'unreachable':
      return 'Blink cannot be reached right now, so no snapshot. Try again later.';
    default:
      return 'Snapshots come from Blink, which is not set up on this hub yet. The picture is from the latest clip.';
  }
}

function statusLine(cam: Camera): string {
  if (cam.online === null) return 'Status unknown';
  const parts = [cam.online ? 'Online' : 'Offline'];
  if (cam.battery) parts.push(`battery ${cam.battery}`);
  return parts.join(', ');
}

/**
 * The marks on a tile's picture while its highlight is active: a border inside the tile (green for a doorbell
 * press and for immediate movement, light yellow for a fresh clip), a bell for a doorbell press, a one-line note for
 * movement and clips. None of it takes pointer events or sits over the middle of the picture, and the meaning is
 * in text as well as colour.
 */
export function TileHighlight({ highlight, nowMs, cameraName }: { highlight: Highlight; nowMs: number; cameraName: string }) {
  const pill = pillText(highlight, cameraName);
  const age = shortAge(nowMs / 1000 - highlight.ts);
  const doorbell = highlight.kind === 'doorbell';
  const said =
    highlight.kind === 'doorbell'
      ? `Doorbell pressed at ${cameraName}`
      : highlight.kind === 'motion'
        ? `Movement at ${cameraName}`
        : `A new clip with movement from ${cameraName}`;
  return (
    <>
      <span className={`tile-hl-border hl-${highlight.kind}`} data-testid="tile-hl-border" aria-hidden="true" />
      <span className="sr-only">{said}</span>
      {doorbell && (
        <span className="tile-hl-bell" data-testid="tile-hl-bell" role="img" aria-label={`Doorbell pressed ${age === 'now' ? 'just now' : `${age} ago`}`}>
          <BellIcon size={26} />
        </span>
      )}
      {pill && (
        <span className={`tile-hl-pill hl-${highlight.kind}`} data-testid="tile-hl-pill" title={highlight.title ?? undefined}>
          <span className="tile-hl-pill-text">{pill}</span>
          <span className="tile-hl-pill-age">{age}</span>
        </span>
      )}
    </>
  );
}

function CameraTile({ cam, timeZone, playerFactory }: { cam: Camera; timeZone: string; playerFactory?: PlayerFactory }) {
  const [busy, setBusy] = useState(false);
  const [note, setNote] = useState<{ tone: string; text: string } | null>(null);
  const [watching, setWatching] = useState(false);
  const { highlight, nowMs } = useHighlight(cam.id);
  const { clearHighlight } = useAlerts();

  const refresh = async () => {
    setBusy(true);
    setNote(null);
    try {
      setNote(snapshotMessage(await api.refreshStill(cam.id)));
    } catch (err) {
      setNote({ tone: 'warn', text: describeError(err) });
    } finally {
      setBusy(false);
    }
  };

  const etag = cam.still_etag;
  const fallback = TILE_WIDTHS[2]!;
  const events = `/events?camera=${encodeURIComponent(cam.id)}`;
  return (
    <article
      className={`tile${highlight ? ' tile-hl' : ''}`}
      data-testid={`tile-${cam.id}`}
      data-highlight={highlight ? highlight.kind : undefined}
      onClick={highlight && !watching ? () => clearHighlight(cam.id) : undefined}
    >
      <div className="tile-still">
        <button type="button" className="tile-still-button" onClick={() => setWatching(true)} aria-label={`Watch ${cam.name} live`}>
          {cam.still ? (
            <img
              src={tileSrc(cam.id, fallback, etag)}
              srcSet={TILE_WIDTHS.map((w) => `${tileSrc(cam.id, w, etag)} ${w}w`).join(', ')}
              sizes={TILE_SIZES}
              width={fallback}
              height={Math.round((fallback * 9) / 16)}
              alt={`Latest picture from ${cam.name}`}
              loading="lazy"
              decoding="async"
            />
          ) : (
            <div className="tile-empty">No picture yet</div>
          )}
          <span className="tile-play" aria-hidden="true">
            ▶ Live
          </span>
        </button>
        {highlight && <TileHighlight highlight={highlight} nowMs={nowMs} cameraName={cam.name} />}
        {cam.unreviewed > 0 && (
          <Link to={events} className="tile-count" title="Events nobody has reviewed yet">
            {cam.unreviewed} new
          </Link>
        )}
      </div>
      {watching && (
        <LiveView
          cameraId={cam.id}
          cameraName={cam.name}
          poster={cam.still ? tileSrc(cam.id, 1280, etag) : undefined}
          onClose={() => setWatching(false)}
          highlighted={!!highlight}
          highlightKind={highlight?.kind}
          playerFactory={playerFactory}
        />
      )}
      <div className="tile-body">
        <div className="tile-head">
          <h2>{cam.name}</h2>
          {cam.type === 'doorbell' && <Badge>Doorbell</Badge>}
          {cam.armed === true && <Badge tone="info" title="Blink says this camera is armed">Armed</Badge>}
          {cam.armed === false && <Badge tone="neutral" title="Blink says this camera is disarmed">Disarmed</Badge>}
        </div>
        <p className="tile-line">
          <span className="muted">Last event </span>
          {cam.last_motion ? (
            <>
              <span data-testid="last-event">{formatTs(cam.last_motion, timeZone)}</span>{' '}
              <span className="muted">({ago(cam.last_motion)})</span>
            </>
          ) : (
            <span className="muted">none yet</span>
          )}
        </p>
        <p className="tile-line muted">
          {statusLine(cam)}
          {cam.still && (
            <>
              {' · '}picture from a {cam.still.source === 'snapshot' ? 'snapshot' : 'clip'}, {formatTs(cam.still.ts, timeZone)}
            </>
          )}
        </p>
        <div className="tile-actions">
          <button type="button" className="btn btn-small" onClick={() => setWatching(true)}>
            Live
          </button>
          <button type="button" className="btn btn-small" onClick={refresh} disabled={busy}>
            {busy ? 'Asking…' : 'Refresh snapshot'}
          </button>
          <Link to={events} className="btn btn-small" aria-label={`Events from ${cam.name}`}>
            Events
          </Link>
        </div>
        {note && (
          <p className={`tile-note tone-${note.tone}`} role="status">
            {note.text}
          </p>
        )}
      </div>
    </article>
  );
}

export function Dashboard({ playerFactory }: { playerFactory?: PlayerFactory } = {}) {
  const { timeZone, isAdmin } = useSession();
  const cams = useResource(() => api.cameras(), []);
  const [showHidden, setShowHidden] = useState(false);
  const refetch = useDebounced(() => cams.reload(true), 300);

  useLive((signal) => {
    switch (signal.t) {
      case 'still':
      case 'event':
      case 'event_updated':
      case 'config_changed':
      case 'blink':
      case 'alert':
      case 'resync':
        refetch();
        break;
      default:
        break;
    }
  });

  if (cams.error && !cams.data) return <ErrorNotice error={cams.error} retry={() => cams.reload(false)} what="the cameras" />;
  if (!cams.data) return <Loading what="cameras" />;

  const all = cams.data.cameras;
  const hidden = all.filter((c) => !c.visible);
  const shown = showHidden ? all : all.filter((c) => c.visible);
  return (
    <section>
      <div className="page-head">
        <h1>Cameras</h1>
        {isAdmin && (
          <Link to="/settings" className="btn btn-small">
            Rename, order, add
          </Link>
        )}
      </div>
      {cams.data.blink !== 'ok' && (
        <Notice kind="info">
          {cams.data.blink === 'not_configured'
            ? 'Blink is not set up on this hub, so camera status and snapshots are not available. Clips, stills and events work without it.'
            : cams.data.blink === 'needs_login'
              ? 'Blink needs a new sign-in. Until then camera status and snapshots are not available. An admin can sign in on the System page.'
              : 'Blink cannot be reached right now. Camera status may be out of date.'}
        </Notice>
      )}
      {cams.error ? <ErrorNotice error={cams.error} retry={() => cams.reload(false)} what="the latest camera data" /> : null}
      {all.length === 0 ? (
        <p className="empty">No cameras yet. Each camera appears when the display uploads its first clip.</p>
      ) : (
        <div className="grid">
          {shown.map((cam) => (
            <CameraTile key={cam.id} cam={cam} timeZone={timeZone} playerFactory={playerFactory} />
          ))}
        </div>
      )}
      {hidden.length > 0 && (
        <p className="muted">
          {hidden.length} hidden {hidden.length === 1 ? 'camera' : 'cameras'}.{' '}
          <button type="button" className="btn-link" onClick={() => setShowHidden(!showHidden)}>
            {showHidden ? 'Hide them' : 'Show them'}
          </button>
        </p>
      )}
    </section>
  );
}
