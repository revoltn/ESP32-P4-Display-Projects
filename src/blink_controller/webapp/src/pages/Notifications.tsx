import { useEffect, useState } from 'react';
import { Link } from 'react-router';
import { describeError } from '../api/endpoints';
import { pushApi, type NotificationPrefs, type PushDevice } from '../api/push';
import { Badge, ErrorNotice, Loading, Notice, useConfirm } from '../components/ui';
import { listNotes, type NoteRecord } from '../lib/offline/notes';
import { clearAll } from '../lib/offline/store';
import { offlineStatus } from '../lib/offline/status';
import { formatTs } from '../lib/time';
import { useCameras } from '../state/cameras';
import { useOffline } from '../state/offline';
import { usePush, type DeviceState } from '../state/push';
import { useSession } from '../state/session';
import { useResource } from '../state/useResource';

const KIND_TEXT: { key: keyof NotificationPrefs['kinds']; label: string; hint: string }[] = [
  { key: 'doorbell', label: 'Doorbell', hint: 'Someone pressed the doorbell.' },
  { key: 'person', label: 'A person', hint: 'An alert in which a person was seen.' },
  { key: 'vehicle', label: 'A vehicle', hint: 'An alert in which a car, truck or bike was seen.' },
  { key: 'animal', label: 'An animal', hint: 'An alert in which an animal was seen.' },
  { key: 'motion', label: 'Any movement alert', hint: 'Every alert, whatever was seen. Can be many.' },
  { key: 'health', label: 'Hub health', hint: 'A display offline, the drive removed, Blink signed out.' },
];

function stateText(state: DeviceState): { title: string; text: string; tone: 'info' | 'ok' | 'warn' } {
  switch (state) {
    case 'unsupported':
      return {
        tone: 'warn',
        title: 'This browser cannot get notifications',
        text: 'On an Android phone, open this page in Chrome and install the app (see below), then turn notifications on here.',
      };
    case 'no-worker':
      return {
        tone: 'warn',
        title: 'Not available on this page',
        text: 'The part of the app that receives notifications is not running here. Reload the page; if this stays, the browser may be blocking site data.',
      };
    case 'blocked':
      return {
        tone: 'warn',
        title: 'Blocked by the browser',
        text: 'Notifications were blocked for this site. In Chrome on Android: tap the icon left of the address (or, in the installed app, press and hold the app icon and tap App info), open Notifications, and allow them. Then press "Check again".',
      };
    case 'off':
      return { tone: 'info', title: 'Off on this device', text: 'Turn them on to be told about the doorbell and alerts, even when the app is closed.' };
    case 'on':
      return { tone: 'ok', title: 'On for this device', text: 'Notifications arrive here even when the app is closed. Choose below what you get.' };
  }
}

function ThisDevice() {
  const push = usePush();
  const [tested, setTested] = useState<string | null>(null);
  const info = stateText(push.state);
  const test = async () => {
    setTested(null);
    const r = await push.test();
    if (r) setTested(r.sent > 0 ? `Sent to ${r.sent} of your devices. It should appear within a few seconds.` : 'The push service did not accept it. Try again in a minute.');
  };
  return (
    <section className="card" aria-labelledby="dev-title" data-testid="this-device" data-state={push.state}>
      <h2 id="dev-title">This device</h2>
      <Notice kind={info.tone === 'ok' ? 'ok' : info.tone === 'warn' ? 'warn' : 'info'} title={info.title}>
        {info.text}
      </Notice>
      {push.error && <Notice kind="error" onClose={() => push.recheck()}>{push.error}</Notice>}
      <div className="actions">
        {push.state === 'off' && (
          <button type="button" className="btn btn-primary btn-big" onClick={() => void push.enable()} disabled={push.busy} data-testid="push-enable">
            {push.busy ? 'Turning on…' : 'Turn on notifications on this device'}
          </button>
        )}
        {push.state === 'on' && (
          <>
            <button type="button" className="btn btn-primary" onClick={() => void test()} data-testid="push-test">
              Send a test
            </button>
            <button type="button" className="btn" onClick={() => void push.disable()} disabled={push.busy} data-testid="push-disable">
              Turn off on this device
            </button>
          </>
        )}
        {push.state === 'blocked' && (
          <button type="button" className="btn" onClick={push.recheck}>
            Check again
          </button>
        )}
      </div>
      {tested && <p className="muted" role="status" data-testid="push-tested">{tested}</p>}
      <h3 className="section-title">The app on this device</h3>
      {push.app.standalone ? (
        <p data-testid="install-state">Installed: you are using the app.</p>
      ) : push.app.canInstall ? (
        <p>
          <button type="button" className="btn" onClick={() => void push.install()} data-testid="install-app">
            Install app
          </button>{' '}
          <span className="muted">It gets its own icon, opens full screen and works offline.</span>
        </p>
      ) : (
        <InstallHelp />
      )}
      <p className="muted small" data-testid="offline-ready">
        {push.app.controlled ? 'Ready for offline use: this device keeps the app and what you last saw.' : 'Offline use starts after the next reload.'}
      </p>
    </section>
  );
}

export function InstallHelp() {
  return (
    <div className="install-help" data-testid="install-help">
      <p>To install the app on an Android phone:</p>
      <ol>
        <li>Open this page in Chrome.</li>
        <li>Tap the menu (three dots, top right).</li>
        <li>Tap “Add to home screen” or “Install app”, then “Install”.</li>
      </ol>
      <p className="muted small">On a computer, Chrome and Edge show an install button at the right of the address bar.</p>
    </div>
  );
}

function DeviceRow({ d, thisId, onChange, canRename }: { d: PushDevice; thisId: number | null; onChange: () => void; canRename: boolean }) {
  const [editing, setEditing] = useState(false);
  const [label, setLabel] = useState(d.label);
  const [error, setError] = useState<unknown>(null);
  const { timeZone } = useSession();
  const confirm = useConfirm();
  const act = async (fn: () => Promise<unknown>) => {
    setError(null);
    try {
      await fn();
      onChange();
    } catch (err) {
      setError(err);
    }
  };
  const remove = () =>
    confirm.ask(
      'Remove this device?',
      thisId === d.id ? 'This device stops getting notifications. You can turn them on again here.' : `“${d.label}” stops getting notifications.`,
      'Remove',
      () => act(() => pushApi.removeDevice(d.id)),
    );
  return (
    <li className="device-row" data-testid="push-device">
      <div className="device-main">
        {editing ? (
          <form
            className="device-rename"
            onSubmit={(e) => {
              e.preventDefault();
              void act(() => pushApi.patchDevice(d.id, { label: label.trim() })).then(() => setEditing(false));
            }}
          >
            <label className="sr-only" htmlFor={`dev-${d.id}`}>
              Name
            </label>
            <input id={`dev-${d.id}`} value={label} maxLength={60} onChange={(e) => setLabel(e.target.value)} autoFocus />
            <button type="submit" className="btn btn-small" disabled={!label.trim()}>
              Save
            </button>
            <button type="button" className="btn btn-small" onClick={() => setEditing(false)}>
              Cancel
            </button>
          </form>
        ) : (
          <strong>{d.label}</strong>
        )}{' '}
        {thisId === d.id && <Badge tone="info">this device</Badge>} {d.muted && <Badge>muted</Badge>}
        {d.fails > 0 && <Badge tone="warn">{d.fails} failed</Badge>}
        <div className="muted small">
          {d.browser}
          {d.last_ok ? ` · last delivered ${formatTs(d.last_ok, timeZone)}` : ' · nothing delivered yet'}
        </div>
      </div>
      <div className="device-actions">
        {canRename && !editing && (
          <>
            <button type="button" className="btn btn-small" onClick={() => setEditing(true)}>
              Rename
            </button>
            <button type="button" className="btn btn-small" onClick={() => void act(() => pushApi.patchDevice(d.id, { muted: !d.muted }))}>
              {d.muted ? 'Unmute' : 'Mute'}
            </button>
          </>
        )}
        <button type="button" className="btn btn-small btn-danger" onClick={remove}>
          Remove
        </button>
      </div>
      {error ? <Notice kind="error" onClose={() => setError(null)}>{describeError(error)}</Notice> : null}
      {confirm.dialog}
    </li>
  );
}

function Devices() {
  const push = usePush();
  const { me, can } = useSession();
  const list = useResource(() => pushApi.devices(), [push.state, push.deviceId]);
  if (list.error && !list.data) return <ErrorNotice error={list.error} retry={() => list.reload(false)} what="your devices" />;
  if (!list.data) return <Loading what="devices" />;
  const mine = list.data.devices.filter((d) => d.user === me.user);
  const others = list.data.devices.filter((d) => d.user !== me.user);
  return (
    <>
      <section className="card" aria-labelledby="mine-title">
        <h2 id="mine-title">My devices</h2>
        {mine.length === 0 ? (
          <p className="muted">No device of yours gets notifications yet.</p>
        ) : (
          <ul className="device-list">
            {mine.map((d) => (
              <DeviceRow key={d.id} d={d} thisId={push.deviceId} canRename onChange={() => list.reload(true)} />
            ))}
          </ul>
        )}
      </section>
      {can('pushDevicesAll') && (
        <section className="card" aria-labelledby="all-title" data-testid="everyone-devices">
          <h2 id="all-title">Everyone’s devices</h2>
          <p className="muted small">
            {(list.data.people ?? []).map((p) => `${p.user}: ${p.devices}`).join(' · ') || 'Nobody has turned notifications on yet.'}
          </p>
          {others.length > 0 && (
            <ul className="device-list">
              {others.map((d) => (
                <li key={d.id} className="device-row" data-testid="other-device">
                  <div className="device-main">
                    <strong>{d.user}</strong>: {d.label}
                    <div className="muted small">{d.browser}</div>
                  </div>
                  <div className="device-actions">
                    <RemoveOther d={d} onDone={() => list.reload(true)} />
                  </div>
                </li>
              ))}
            </ul>
          )}
        </section>
      )}
    </>
  );
}

function RemoveOther({ d, onDone }: { d: PushDevice; onDone: () => void }) {
  const confirm = useConfirm();
  return (
    <>
      <button
        type="button"
        className="btn btn-small btn-danger"
        onClick={() => confirm.ask(`Remove ${d.user}’s device?`, `“${d.label}” stops getting notifications until ${d.user} turns them on again.`, 'Remove', async () => {
          await pushApi.removeDevice(d.id);
          onDone();
        })}
      >
        Remove
      </button>
      {confirm.dialog}
    </>
  );
}

function Preferences() {
  const prefs = useResource(() => pushApi.prefs(), []);
  const { cameras } = useCameras();
  const [draft, setDraft] = useState<NotificationPrefs | null>(null);
  const [saved, setSaved] = useState(false);
  const [error, setError] = useState<unknown>(null);
  useEffect(() => {
    if (prefs.data) setDraft(prefs.data);
  }, [prefs.data]);
  if (prefs.error && !prefs.data) return <ErrorNotice error={prefs.error} retry={() => prefs.reload(false)} what="your preferences" />;
  if (!draft) return <Loading what="your preferences" />;
  const change = (next: NotificationPrefs) => {
    setDraft(next);
    setSaved(false);
  };
  const save = async () => {
    setError(null);
    try {
      const out = await pushApi.savePrefs(draft);
      prefs.set(out);
      setSaved(true);
    } catch (err) {
      setError(err);
    }
  };
  const allCams = draft.cameras === 'all';
  const chosen = new Set(allCams ? cameras.map((c) => c.id) : draft.cameras);
  return (
    <section className="card prefs" aria-labelledby="prefs-title" data-testid="prefs">
      <h2 id="prefs-title">What I get</h2>
      <label className="check big-check">
        <input type="checkbox" checked={draft.on} onChange={(e) => change({ ...draft, on: e.target.checked })} data-testid="prefs-on" />
        Notifications on (all my devices)
      </label>
      <fieldset disabled={!draft.on}>
        <legend>Tell me about</legend>
        {KIND_TEXT.map((k) => (
          <label key={k.key} className="check big-check">
            <input
              type="checkbox"
              checked={draft.kinds[k.key]}
              onChange={(e) => change({ ...draft, kinds: { ...draft.kinds, [k.key]: e.target.checked } })}
              data-testid={`kind-${k.key}`}
            />
            <span>
              {k.label}
              <span className="muted small block">{k.hint}</span>
            </span>
          </label>
        ))}
      </fieldset>
      <fieldset disabled={!draft.on}>
        <legend>Cameras</legend>
        <label className="check big-check">
          <input type="checkbox" checked={allCams} onChange={(e) => change({ ...draft, cameras: e.target.checked ? 'all' : cameras.map((c) => c.id) })} />
          All cameras
        </label>
        {!allCams &&
          cameras.map((c) => (
            <label key={c.id} className="check big-check indent">
              <input
                type="checkbox"
                checked={chosen.has(c.id)}
                onChange={(e) => {
                  const next = new Set(chosen);
                  if (e.target.checked) next.add(c.id);
                  else next.delete(c.id);
                  change({ ...draft, cameras: [...next] });
                }}
              />
              {c.name}
            </label>
          ))}
      </fieldset>
      <fieldset disabled={!draft.on}>
        <legend>Quiet hours</legend>
        <label className="check big-check">
          <input type="checkbox" checked={draft.quiet.on} onChange={(e) => change({ ...draft, quiet: { ...draft.quiet, on: e.target.checked } })} data-testid="quiet-on" />
          Nothing between
        </label>
        <div className="quiet-times">
          <label>
            <span className="sr-only">From</span>
            <input type="time" value={draft.quiet.start} disabled={!draft.quiet.on} onChange={(e) => change({ ...draft, quiet: { ...draft.quiet, start: e.target.value } })} />
          </label>
          <span>and</span>
          <label>
            <span className="sr-only">To</span>
            <input type="time" value={draft.quiet.end} disabled={!draft.quiet.on} onChange={(e) => change({ ...draft, quiet: { ...draft.quiet, end: e.target.value } })} />
          </label>
        </div>
        <label className="check big-check">
          <input
            type="checkbox"
            checked={draft.quiet.doorbell}
            disabled={!draft.quiet.on}
            onChange={(e) => change({ ...draft, quiet: { ...draft.quiet, doorbell: e.target.checked } })}
          />
          The doorbell still comes through
        </label>
        <p className="muted small">Times are the hub’s time zone.</p>
      </fieldset>
      {error ? <Notice kind="error" onClose={() => setError(null)}>{describeError(error)}</Notice> : null}
      <div className="actions">
        <button type="button" className="btn btn-primary" onClick={() => void save()} data-testid="prefs-save">
          Save
        </button>
        {saved && <span className="muted" role="status">Saved.</span>}
      </div>
    </section>
  );
}

function History({ timeZone }: { timeZone: string }) {
  const [notes, setNotes] = useState<NoteRecord[] | null>(null);
  useEffect(() => {
    let live = true;
    const load = () => void listNotes().then((n) => live && setNotes(n));
    load();
    const onMsg = (e: MessageEvent) => (e.data as { t?: string } | null)?.t === 'note' && load();
    navigator.serviceWorker?.addEventListener('message', onMsg);
    document.addEventListener('visibilitychange', load);
    return () => {
      live = false;
      navigator.serviceWorker?.removeEventListener('message', onMsg);
      document.removeEventListener('visibilitychange', load);
    };
  }, []);
  return (
    <section className="card" aria-labelledby="hist-title" data-testid="notes-history">
      <h2 id="hist-title">Received on this device</h2>
      {notes === null ? (
        <Loading />
      ) : notes.length === 0 ? (
        <p className="muted">Nothing yet. The last 50 notifications are kept here, readable offline.</p>
      ) : (
        <ul className="notes">
          {notes.map((n) => (
            <li key={n.id}>
              <Link to={n.url}>{n.title}</Link>
              <div className="muted small">
                {n.body ? `${n.body} · ` : ''}
                {formatTs(n.at / 1000, timeZone)}
              </div>
            </li>
          ))}
        </ul>
      )}
    </section>
  );
}

function Forget() {
  const confirm = useConfirm();
  return (
    <section className="card" aria-labelledby="forget-title">
      <h2 id="forget-title">Data on this device</h2>
      <p className="muted small">
        For offline use this device keeps the camera list, the last timeline, recent events and their pictures (up to about 30 MB),
        and the last 50 notifications. It is all forgotten when you sign out or someone else signs in here.
      </p>
      <button
        type="button"
        className="btn"
        onClick={() =>
          confirm.ask('Forget the data on this device?', 'Offline copies and the notification list are removed. Notifications stay on.', 'Forget', async () => {
            await clearAll({ outbox: true });
            offlineStatus.notify('The data on this device was forgotten.');
          })
        }
        data-testid="forget-data"
      >
        Forget data on this device
      </button>
      {confirm.dialog}
    </section>
  );
}

export function Notifications() {
  const { timeZone } = useSession();
  const status = useOffline();
  const hubNeeded = status.offline;
  return (
    <section className="notifications-page">
      <div className="page-head">
        <h1>Notifications</h1>
      </div>
      <ThisDevice />
      {hubNeeded ? (
        <Notice kind="info" title="Needs the hub">
          Your devices and preferences can be changed when the hub can be reached.
        </Notice>
      ) : (
        <>
          <Preferences />
          <Devices />
        </>
      )}
      <History timeZone={timeZone} />
      <Forget />
    </section>
  );
}
