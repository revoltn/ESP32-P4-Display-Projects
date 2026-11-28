import { useEffect, useState } from 'react';
import { Link, useLocation } from 'react-router';
import { api, describeError } from '../api/endpoints';
import type { PushDescription, StoragePlace, SweepReport } from '../api/types';
import { ActivityLog } from '../components/ActivityLog';
import { BlinkPanel } from '../components/BlinkPanel';
import { DeviceCard } from '../components/DeviceCard';
import { HealthCard } from '../components/HealthCard';
import { AdminOnly } from '../components/Layout';
import { Badge, Dl, ErrorNotice, Loading, Meter, Notice, useConfirm } from '../components/ui';
import { bytes, percent } from '../lib/format';
import { ago, duration, formatEventTime, formatIso, formatTs, isoToEpoch } from '../lib/time';
import { useLive } from '../state/live';
import { useSession } from '../state/session';
import { useDebounced, useResource } from '../state/useResource';

/** "ffmpeg version 7.1-full_build-www.gyan.dev Copyright (c) ..." -> "7.1-full_build-www.gyan.dev". */
export function toolVersion(banner: string | null): string | null {
  if (!banner) return null;
  const m = /version\s+(\S+)/.exec(banner);
  return m ? m[1]! : banner.split(/\s+/).slice(0, 3).join(' ');
}

function sweepText(r: SweepReport): string {
  const removed = (r.by_age ?? 0) + (r.by_size ?? 0);
  if (!removed) return 'Nothing was old enough to remove.';
  return `Removed ${removed} ${removed === 1 ? 'event' : 'events'} (${r.by_age} by age, ${r.by_size} by size), freeing ${bytes(r.freed_bytes)}.`;
}

function RecentSystemEvents({ timeZone }: { timeZone: string }) {
  const events = useResource(() => api.events({ kind: 'system', limit: 15 }), []);
  const refetch = useDebounced(() => events.reload(true), 500);
  useLive((s) => {
    if ((s.t === 'event' && s.kind === 'system') || s.t === 'resync') refetch();
  });
  return (
    <section className="card">
      <div className="card-head">
        <h2>Hub log</h2>
        <Link to="/events?kind=system" className="small">
          All system events
        </Link>
      </div>
      {events.error ? <ErrorNotice error={events.error} retry={() => events.reload(false)} what="the log" /> : null}
      {!events.data ? (
        <Loading />
      ) : events.data.events.length === 0 ? (
        <p className="muted">Nothing yet.</p>
      ) : (
        <ul className="log" data-testid="hub-log">
          {events.data.events.map((e) => (
            <li key={e.id}>
              <span className="log-time">{formatEventTime(e, timeZone)}</span> <span>{e.message ?? e.code}</span>
            </li>
          ))}
        </ul>
      )}
    </section>
  );
}

/** A mounted folder from the server, or (bad) the container's own disk. */
export function StoragePlaceText({ place }: { place: StoragePlace }) {
  if (!place.known) return <span className="muted">{place.path}: cannot tell on this system</span>;
  const m = place.mount;
  return (
    <span data-testid={`storage-${place.path}`}>
      {place.own_mount ? (
        <Badge tone="ok">mounted from the server</Badge>
      ) : (
        <Badge tone="bad" title="Lost when the container is recreated">inside the container</Badge>
      )}{' '}
      {m && (
        <span className="muted small">
          <code>{m.root}</code> ({m.fstype}) at <code>{m.point}</code>
        </span>
      )}
    </span>
  );
}

const PUSH_TONE = { off: 'neutral', registering: 'info', connected: 'ok', reconnecting: 'warn', error: 'bad' } as const;

/** Blink push events (spike H4): off unless the configuration switch and the hub's environment switch are both on. */
export function PushPanel({ push }: { push: PushDescription }) {
  const c = push.counts;
  const extra = [...Object.entries(c.rejected).map(([k, n]) => `${k.replace(/_/g, ' ')} ${n}`)];
  return (
    <section className="card" data-testid="push-panel">
      <h2>Blink push</h2>
      <Dl
        items={[
          ['State', <Badge key="s" tone={PUSH_TONE[push.state] ?? 'neutral'}>{push.state}</Badge>],
          ['Why', push.detail || null],
          ['Last push', push.last_push_age_s === null ? (push.state === 'off' ? null : 'None yet') : `${duration(push.last_push_age_s)} ago`],
          ['Doorbell presses', push.state === 'off' ? null : String(c.doorbell_press)],
          ['Motion pushes', push.state === 'off' ? null : String(c.camera_motion)],
          [
            'Movement on tiles',
            push.state === 'off' || c.motion_sent === undefined
              ? null
              : `${c.motion_sent} sent, ${(c.motion_rate_limited ?? 0) + (c.motion_after_press ?? 0) + (c.motion_off ?? 0)} held back`,
          ],
          ['Repeats ignored', c.deduped || c.redelivered ? `${c.deduped} close presses, ${c.redelivered} redelivered` : null],
          ['Not used', extra.length ? extra.join(', ') : null],
          ['Other kinds', Object.keys(c.other).length ? Object.entries(c.other).map(([k, n]) => `${k} ${n}`).join(', ') : null],
          ['Receipts', c.acked || c.ack_failed ? `${c.acked} sent, ${c.ack_failed} failed` : null],
          [
            'Blink client id',
            push.client_id.header_shape || push.client_id.account_shape
              ? `header: ${push.client_id.header_shape ?? 'none'}; account: ${push.client_id.account_shape ?? 'none'}${push.client_id.used ? `; used the ${push.client_id.used}` : ''}`
              : null,
          ],
        ]}
      />
      {push.recent.length > 0 && (
        <ul className="log" data-testid="push-recent">
          {push.recent.slice(0, 6).map((r, i) => (
            <li key={`${r.at}-${i}`}>
              <span className="log-time">{ago(r.at)}</span>{' '}
              <span>
                {r.kind.replace(/_/g, ' ')}
                {r.camera ? ` at ${r.camera}` : ''}
                {r.age_s !== null ? `, ${r.age_s} s after Blink stamped it` : ''}: {r.outcome}
              </span>
            </li>
          ))}
        </ul>
      )}
      {push.state === 'off' && (
        <p className="muted small">
          Off. It needs two switches: <code>system.push_events</code> in the configuration ({push.switches.config ? 'on' : 'off'}) and the hub's{' '}
          <code>BLINK_HUB_PUSH=1</code> ({push.switches.env ? 'on' : 'off'}).
        </p>
      )}
    </section>
  );
}

export function System() {
  const { timeZone } = useSession();
  const location = useLocation();
  const sys = useResource(() => api.system(), []);
  const refetch = useDebounced(() => sys.reload(true), 500);
  const [sweep, setSweep] = useState<{ busy: boolean; text?: string; error?: unknown }>({ busy: false });
  const confirm = useConfirm();

  useLive((s) => {
    if (['device', 'blink', 'config_changed', 'config_rejected', 'resync', 'event'].includes(s.t)) refetch();
  });

  // Heartbeats are not pushed to pages; a slow refresh keeps "last contact" honest.
  useEffect(() => {
    const t = setInterval(() => sys.reload(true), 30_000);
    return () => clearInterval(t);
  }, [sys.reload]);

  useEffect(() => {
    if (location.hash && sys.data) document.getElementById(location.hash.slice(1))?.scrollIntoView();
  }, [location.hash, sys.data]);

  if (sys.error && !sys.data) return <ErrorNotice error={sys.error} retry={() => sys.reload(false)} what="the system page" />;
  if (!sys.data) return <Loading what="system data" />;
  const d = sys.data;
  const used = d.share.total_bytes !== null && d.share.free_bytes !== null ? d.share.total_bytes - d.share.free_bytes : null;
  const lastSweep = d.share.last_sweep as (SweepReport & { at?: number }) | null;
  const lastClip = isoToEpoch(d.share.last_clip_at);

  const runSweep = () =>
    confirm.ask(
      'Run the clean-up now?',
      'Clips older than the retention settings are deleted from the share now, then the oldest if the library is over its size cap. Pinned events and the last 24 hours are kept.',
      'Run clean-up',
      async () => {
        setSweep({ busy: true });
        try {
          setSweep({ busy: false, text: sweepText(await api.sweep()) });
          sys.reload(true);
        } catch (error) {
          setSweep({ busy: false, error });
        }
      },
    );

  return (
    <section>
      <div className="page-head">
        <h1>System</h1>
      </div>
      {d.config.rejection && (
        <Notice kind="warn" title="A hand edit of config.json was refused.">
          The hub keeps running on version {d.config.version}. {d.config.rejection.errors.slice(0, 3).map((e) => `${e.loc}: ${e.msg}`).join('; ')}
        </Notice>
      )}
      <div className="cards">
        <HealthCard timeZone={timeZone} />
        <section className="card">
          <h2>Hub</h2>
          <Dl
            items={[
              ['Version', d.hub.version],
              ['Running for', duration(d.hub.uptime_s)],
              ['Started', formatIso(d.hub.started_at, timeZone, 'long')],
              ['Time zone', `${d.time.timezone} (${d.time.tz_posix})`],
              ['Hub time', formatTs(d.time.now, timeZone, 'long')],
              ['Configuration', `version ${d.config.version}`],
              ['Open pages', String(d.sockets.web)],
              ['Python', d.hub.python],
              ['FFmpeg', toolVersion(d.hub.ffmpeg)],
            ]}
          />
        </section>

        <section className="card">
          <h2>Share</h2>
          <Dl
            items={[
              ['Folder', d.share.network_path ? <code>{d.share.network_path}</code> : null],
              ['Clips saved on', d.storage ? <StoragePlaceText place={d.storage.share} /> : null],
              ['Hub data on', d.storage ? <StoragePlaceText place={d.storage.data} /> : null],
              [
                'Disk',
                used !== null && d.share.total_bytes ? (
                  <>
                    {bytes(d.share.free_bytes)} free of {bytes(d.share.total_bytes)}
                    <Meter value={percent(used, d.share.total_bytes)} label="Disk used" />
                  </>
                ) : (
                  'Unknown'
                ),
              ],
              [
                'Clip library',
                <>
                  {bytes(d.share.library_bytes)} of {bytes(d.share.cap_bytes)} cap
                  <Meter value={percent(d.share.library_bytes, d.share.cap_bytes)} label="Library size against its cap" warnAt={90} />
                </>,
              ],
              ['Clips', String(d.share.clips)],
              ['Events', String(d.share.events)],
              ['Last clip', lastClip ? `${formatTs(lastClip, timeZone)} (${ago(lastClip)})` : 'None yet'],
              ['Last clean-up', lastSweep?.at ? `${formatTs(lastSweep.at, timeZone)}: ${sweepText(lastSweep)}` : 'Not yet'],
              ['Waiting uploads', d.ingest.partial ? String(d.ingest.partial) : null],
              ['Refused clips', d.ingest.rejected ? String(d.ingest.rejected) : null],
              ['Clips without stills', d.ingest.stills_failed ? String(d.ingest.stills_failed) : null],
              ['Processing queue', d.pipeline.queued ? String(d.pipeline.queued) : null],
            ]}
          />
          <AdminOnly>
            <div className="actions">
              <button type="button" className="btn" onClick={runSweep} disabled={sweep.busy}>
                {sweep.busy ? 'Cleaning up…' : 'Run clean-up now'}
              </button>
            </div>
            {sweep.text && <Notice kind="ok">{sweep.text}</Notice>}
            {sweep.error ? <Notice kind="error">{describeError(sweep.error)}</Notice> : null}
          </AdminOnly>
        </section>

        <BlinkPanel blink={d.blink} onChanged={() => sys.reload(true)} />
        {d.push && <PushPanel push={d.push} />}
      </div>

      <h2 className="section-title">Displays</h2>
      {d.devices.length === 0 ? (
        <p className="empty">
          No displays yet.{' '}
          <AdminOnly>
            <Link to="/settings/displays">Add one</Link>.
          </AdminOnly>
        </p>
      ) : (
        <div className="cards">
          {d.devices.map((dev) => (
            <DeviceCard key={dev.id} device={dev} timeZone={timeZone} />
          ))}
        </div>
      )}

      <RecentSystemEvents timeZone={timeZone} />
      <AdminOnly>
        <ActivityLog timeZone={timeZone} />
      </AdminOnly>
      {confirm.dialog}
    </section>
  );
}
