import { useCallback, useEffect, useMemo, useRef, useState, type FormEvent } from 'react';
import { ApiError } from '../../api/client';
import { api, describeError } from '../../api/endpoints';
import type { Camera, CameraCfg, ConfigBody } from '../../api/types';
import { ErrorNotice, Loading, Notice, useConfirm } from '../../components/ui';
import {
  DEFAULT_HIGHLIGHTS,
  DEFAULT_TALK_GAIN_DB,
  DISPLAY_TILES,
  HIGHLIGHT_KEYS,
  HIGHLIGHT_LABELS,
  HL_MAX_S,
  HL_MIN_S,
  cameraIdFor,
  clipOwner,
  freeId,
  matchKey,
  rebaseCameras,
  sameCameras,
  shownOn,
  sortCameras,
  summaryFor,
  TALK_GAIN_MAX_DB,
  validHighlightSeconds,
  validTalkGain,
  withOrder,
  type HighlightKey,
} from '../../lib/cameras';
import { ago, formatTs } from '../../lib/time';
import { useLive } from '../../state/live';
import { useSession } from '../../state/session';
import { useDebounced, useResource } from '../../state/useResource';
import { tileSrc } from '../Dashboard';

/** What the page edits: the camera list and each display's tiles. */
interface Draft {
  cams: CameraCfg[];
  summaries: Record<string, string[]>;
}

function draftOf(body: ConfigBody): Draft {
  const summaries: Record<string, string[]> = {};
  for (const [id, dev] of Object.entries(body.config.esp_devices ?? {})) summaries[id] = [...(dev.summary_cameras ?? [])];
  return { cams: sortCameras(body.config.system.cameras ?? []), summaries };
}

/** The tiles a display shows, as stored (empty = automatic). */
function storedSummary(d: Draft, deviceId: string): string[] {
  return summaryFor(d.cams, shownOn(d.cams, d.summaries[deviceId] ?? []));
}

function same(a: unknown, b: unknown): boolean {
  return JSON.stringify(a) === JSON.stringify(b);
}

/** The merge patch that turns `base` into `draft`, or undefined when nothing changed. */
export function camerasPatch(base: Draft, draft: Draft): Record<string, unknown> | undefined {
  const patch: Record<string, unknown> = {};
  if (!sameCameras(base.cams, draft.cams)) patch.system = { cameras: withOrder(draft.cams) };
  const devices: Record<string, unknown> = {};
  for (const id of Object.keys(draft.summaries)) {
    const now = storedSummary(draft, id);
    if (!same(storedSummary(base, id), now)) devices[id] = { summary_cameras: now };
  }
  if (Object.keys(devices).length) patch.esp_devices = devices;
  return Object.keys(patch).length ? patch : undefined;
}

/** The changes in plain words, for the save bar. */
export function describeChanges(base: Draft, draft: Draft, displayName: (id: string) => string): string[] {
  const out: string[] = [];
  const before = new Map(base.cams.map((c) => [c.id, c]));
  const after = new Map(draft.cams.map((c) => [c.id, c]));
  for (const c of draft.cams) {
    const old = before.get(c.id);
    if (!old) {
      out.push(`Add ${c.name}`);
      continue;
    }
    if (old.name !== c.name) out.push(`Rename ${old.name} to ${c.name}`);
    if (old.blink_name !== c.blink_name) out.push(`${c.name}: name in Blink “${old.blink_name}” → “${c.blink_name}”`);
    if (old.type !== c.type) out.push(`${c.name}: ${c.type === 'doorbell' ? 'doorbell' : 'camera'}`);
    if (old.visible !== c.visible) out.push(`${c.visible ? 'Show' : 'Hide'} ${c.name}`);
    for (const k of HIGHLIGHT_KEYS) {
      const was = old.highlights?.[k] ?? DEFAULT_HIGHLIGHTS[k];
      const now = c.highlights?.[k] ?? DEFAULT_HIGHLIGHTS[k];
      const label = HIGHLIGHT_LABELS[k].title.toLowerCase();
      if (was.on !== now.on) out.push(`${c.name}: ${label} highlight ${now.on ? 'on' : 'off'}`);
      else if (was.s !== now.s) out.push(`${c.name}: ${label} highlight ${now.s} s`);
    }
    const talkWas = old.talk_gain_db ?? null;
    const talkNow = c.talk_gain_db ?? null;
    if (talkWas !== talkNow) out.push(`${c.name}: talk loudness ${talkNow === null ? 'as all cameras' : `+${talkNow} dB`}`);
  }
  for (const c of base.cams) if (!after.has(c.id)) out.push(`Remove ${c.name}`);
  const keptBefore = base.cams.filter((c) => after.has(c.id)).map((c) => c.id);
  const keptAfter = draft.cams.filter((c) => before.has(c.id)).map((c) => c.id);
  if (!same(keptBefore, keptAfter)) out.push('Change the order');
  for (const id of Object.keys(draft.summaries)) {
    const was = shownOn(base.cams, base.summaries[id] ?? []);
    const now = shownOn(draft.cams, draft.summaries[id] ?? []);
    const name = (cid: string) => after.get(cid)?.name ?? before.get(cid)?.name ?? cid;
    for (const cid of now) if (!was.has(cid) && before.has(cid)) out.push(`${displayName(id)}: add ${name(cid)}`);
    for (const cid of was) if (!now.has(cid) && after.has(cid)) out.push(`${displayName(id)}: take off ${name(cid)}`);
  }
  return out;
}

/** Problems that block saving, by camera id. */
export function rowErrors(cams: CameraCfg[]): Map<string, string[]> {
  const errs = new Map<string, string[]>();
  for (const c of cams) {
    const list: string[] = [];
    if (!c.name.trim()) list.push('Give it a name.');
    if (c.name.length > 64) list.push('At most 64 characters.');
    if (c.blink_name.length > 64) list.push('The Blink name has at most 64 characters.');
    for (const k of HIGHLIGHT_KEYS) {
      const h = c.highlights?.[k];
      if (h && !validHighlightSeconds(h.s)) list.push(`${HIGHLIGHT_LABELS[k].title}: whole seconds from ${HL_MIN_S} to ${HL_MAX_S}.`);
    }
    if (!validTalkGain(c.talk_gain_db)) list.push(`Talk loudness: whole dB from 0 to ${TALK_GAIN_MAX_DB}.`);
    const key = matchKey(c.blink_name);
    const twin = key ? cams.find((o) => o.id !== c.id && matchKey(o.blink_name) === key) : undefined;
    if (twin) list.push(`${twin.name || twin.id} has the same name in the Blink app; clips can go to only one of them.`);
    if (list.length) errs.set(c.id, list);
  }
  return errs;
}

function AddCamera({ cams, onAdd }: { cams: CameraCfg[]; onAdd: (cam: CameraCfg) => void }) {
  const [name, setName] = useState('');
  const [blinkName, setBlinkName] = useState('');
  const [type, setType] = useState<CameraCfg['type']>('camera');
  const [error, setError] = useState<string | null>(null);

  const add = (e: FormEvent) => {
    e.preventDefault();
    const shown = name.trim();
    const inBlink = (blinkName.trim() || shown).slice(0, 64);
    if (!shown) {
      setError('Give it a name.');
      return;
    }
    const owner = clipOwner(cams, inBlink);
    if (owner) {
      setError(`Clips named “${inBlink}” already go to ${owner.name}. Use the camera's exact name in the Blink app.`);
      return;
    }
    const id = freeId(cameraIdFor(inBlink), new Set(cams.map((c) => c.id)));
    onAdd({
      id,
      name: shown.slice(0, 64),
      blink_name: inBlink,
      type,
      order: cams.length + 1,
      visible: true,
      blink_id: '',
      highlights: DEFAULT_HIGHLIGHTS,
      talk_gain_db: null,
    });
    setName('');
    setBlinkName('');
    setType('camera');
    setError(null);
  };

  return (
    <form className="card" onSubmit={add} aria-labelledby="add-camera-title">
      <h2 id="add-camera-title">Add a camera before its first clip</h2>
      <p className="muted small">
        Optional. A camera also appears by itself when the display uploads its first clip. Adding it here first lets you pick its name and
        place now.
      </p>
      <div className="field-grid">
        <div className="field">
          <label htmlFor="new-cam-name">Name</label>
          <input id="new-cam-name" value={name} onChange={(e) => setName(e.target.value)} maxLength={64} placeholder="Back yard" />
          <span className="field-help">Shown on the display and on this site.</span>
        </div>
        <div className="field">
          <label htmlFor="new-cam-blink">Name in the Blink app</label>
          <input id="new-cam-blink" value={blinkName} onChange={(e) => setBlinkName(e.target.value)} maxLength={64} placeholder="Same as the name" />
          <span className="field-help">Clips are matched by this name. Spaces and capitals do not matter.</span>
        </div>
        <div className="field">
          <label htmlFor="new-cam-type">Kind</label>
          <select id="new-cam-type" value={type} onChange={(e) => setType(e.target.value as CameraCfg['type'])}>
            <option value="camera">Camera</option>
            <option value="doorbell">Doorbell</option>
          </select>
        </div>
      </div>
      <div className="actions">
        <button type="submit" className="btn">
          Add to the list
        </button>
      </div>
      {error && <Notice kind="error">{error}</Notice>}
    </form>
  );
}

/** The camera's three tile highlights: on or off, and for how many seconds. A doorbell press only on a doorbell. */
function Highlights({ cam, update }: { cam: CameraCfg; update: (fields: Partial<CameraCfg>) => void }) {
  const p = `cam-${cam.id}-hl`;
  const hl = cam.highlights ?? DEFAULT_HIGHLIGHTS;
  const set = (k: HighlightKey, fields: Partial<{ on: boolean; s: number }>) => update({ highlights: { ...hl, [k]: { ...hl[k], ...fields } } });
  const keys = HIGHLIGHT_KEYS.filter((k) => k !== 'doorbell' || cam.type === 'doorbell');
  return (
    <fieldset className="cam-hl" data-testid={`highlights-${cam.id}`}>
      <legend>Highlights on the tile</legend>
      {keys.map((k) => {
        const h = hl[k];
        const bad = !validHighlightSeconds(h.s);
        return (
          <div className="cam-hl-item" key={k}>
            <label className="check" title={HIGHLIGHT_LABELS[k].help}>
              <input type="checkbox" checked={h.on} onChange={(e) => set(k, { on: e.target.checked })} aria-label={`${HIGHLIGHT_LABELS[k].title} highlight on`} />{' '}
              {HIGHLIGHT_LABELS[k].title}
            </label>
            <input
              id={`${p}-${k}`}
              className="cam-hl-s"
              type="number"
              inputMode="numeric"
              min={HL_MIN_S}
              max={HL_MAX_S}
              step={1}
              value={Number.isNaN(h.s) ? '' : h.s}
              disabled={!h.on}
              aria-label={`${HIGHLIGHT_LABELS[k].title} highlight seconds`}
              aria-invalid={bad || undefined}
              onChange={(e) => set(k, { s: e.target.value === '' ? Number.NaN : Number(e.target.value) })}
            />
            <span className="muted small">s</span>
          </div>
        );
      })}
    </fieldset>
  );
}

/**
 * How loud talk from the browser reaches this camera's speaker: the setting for all cameras
 * (system.live.talk_gain_db) or the camera's own talk_gain_db. Shown for every camera; only those
 * that can talk use it.
 */
function TalkLoudness({ cam, systemGain, update }: { cam: CameraCfg; systemGain: number; update: (fields: Partial<CameraCfg>) => void }) {
  const own = cam.talk_gain_db ?? null;
  const value = own ?? systemGain;
  const id = `cam-${cam.id}-talk`;
  return (
    <fieldset className="cam-hl cam-talk" data-testid={`talk-gain-${cam.id}`}>
      <legend>Talk loudness</legend>
      <label className="check" title="The boost for talking from the browser to this camera, when it has none of its own (All settings: system.live.talk_gain_db)">
        <input
          type="checkbox"
          checked={own === null}
          onChange={(e) => update({ talk_gain_db: e.target.checked ? null : systemGain })}
          aria-label={`${cam.name}: talk loudness as all cameras`}
        />{' '}
        As all cameras (+{systemGain} dB)
      </label>
      <div className="cam-hl-item">
        <input
          id={id}
          className="cam-talk-range"
          type="range"
          min={0}
          max={TALK_GAIN_MAX_DB}
          step={1}
          value={value}
          disabled={own === null}
          aria-label={`${cam.name}: talk loudness in dB`}
          aria-valuetext={`+${value} dB`}
          onChange={(e) => update({ talk_gain_db: Number(e.target.value) })}
        />
        <span className="cam-talk-value" aria-hidden="true">
          +{value} dB
        </span>
      </div>
      <span className="muted small">Boost for talking from the browser; the live view can try values (admins).</span>
    </fieldset>
  );
}

function CameraRow({
  cam,
  index,
  count,
  live,
  timeZone,
  systemGain,
  displays,
  onDisplay,
  displayFull,
  errors,
  update,
  move,
  toggleDisplay,
  remove,
}: {
  cam: CameraCfg;
  index: number;
  count: number;
  live: Camera | undefined;
  timeZone: string;
  systemGain: number;
  displays: { id: string; name: string }[];
  onDisplay: (deviceId: string) => boolean;
  displayFull: (deviceId: string) => boolean;
  errors: string[] | undefined;
  update: (fields: Partial<CameraCfg>) => void;
  move: (by: number) => void;
  toggleDisplay: (deviceId: string) => void;
  remove: () => void;
}) {
  const p = `cam-${cam.id}`;
  return (
    <article className="card cam-row" data-testid={`camrow-${cam.id}`}>
      <div className="cam-still">
        {live?.still ? (
          <img src={tileSrc(cam.id, 320, live.still_etag)} width={320} height={180} alt={`Latest picture from ${cam.name}`} loading="lazy" decoding="async" />
        ) : (
          <div className="tile-empty">No picture yet</div>
        )}
      </div>
      <div className="cam-fields">
        <div className="field-grid">
          <div className={`field${errors?.length ? ' invalid' : ''}`}>
            <label htmlFor={`${p}-name`}>Name</label>
            <input id={`${p}-name`} value={cam.name} maxLength={64} onChange={(e) => update({ name: e.target.value })} aria-invalid={!cam.name.trim() || undefined} />
          </div>
          <div className="field">
            <label htmlFor={`${p}-blink`}>Name in the Blink app</label>
            <input id={`${p}-blink`} value={cam.blink_name} maxLength={64} onChange={(e) => update({ blink_name: e.target.value })} />
          </div>
          <div className="field">
            <label htmlFor={`${p}-type`}>Kind</label>
            <select id={`${p}-type`} value={cam.type} onChange={(e) => update({ type: e.target.value as CameraCfg['type'] })}>
              <option value="camera">Camera</option>
              <option value="doorbell">Doorbell</option>
            </select>
          </div>
        </div>
        {errors?.length ? (
          <ul className="field-errors">
            {errors.map((e) => (
              <li key={e}>{e}</li>
            ))}
          </ul>
        ) : null}
        <div className="check-row">
          <label className="check">
            <input type="checkbox" checked={cam.visible} onChange={(e) => update({ visible: e.target.checked })} /> Show this camera
          </label>
          {displays.map((d) => {
            const on = onDisplay(d.id);
            const blocked = !cam.visible || (!on && displayFull(d.id));
            return (
              <label className="check" key={d.id} title={!cam.visible ? 'Hidden cameras get no tile.' : blocked ? `${d.name} has ${DISPLAY_TILES} tiles; take one off first.` : undefined}>
                <input type="checkbox" checked={on && cam.visible} disabled={blocked} onChange={() => toggleDisplay(d.id)} /> Tile on {d.name}
              </label>
            );
          })}
        </div>
        <Highlights cam={cam} update={update} />
        <TalkLoudness cam={cam} systemGain={systemGain} update={update} />
        <p className="muted small cam-meta">
          {live?.last_motion ? (
            <>
              Last clip {formatTs(live.last_motion, timeZone)} ({ago(live.last_motion)})
            </>
          ) : (
            'No clips yet'
          )}
          {' · '}folder <code>clips/{cam.id}</code>
          {' · '}
          {live && live.online !== null ? (
            <>
              in Blink: {live.online ? 'online' : 'offline'}
              {live.battery ? `, battery ${live.battery}` : ''}
            </>
          ) : cam.blink_id ? (
            'linked to Blink'
          ) : (
            'not matched to a Blink camera yet'
          )}
        </p>
        <div className="actions">
          <button type="button" className="btn btn-small" onClick={() => move(-1)} disabled={index === 0} aria-label={`Move ${cam.name} up`}>
            ↑ Up
          </button>
          <button type="button" className="btn btn-small" onClick={() => move(1)} disabled={index === count - 1} aria-label={`Move ${cam.name} down`}>
            ↓ Down
          </button>
          <button type="button" className="btn btn-small btn-danger" onClick={remove}>
            Remove
          </button>
        </div>
      </div>
    </article>
  );
}

export function CamerasSettings() {
  const { timeZone } = useSession();
  const [base, setBase] = useState<ConfigBody | null>(null);
  const [draft, setDraft] = useState<Draft | null>(null);
  const [loadError, setLoadError] = useState<unknown>(null);
  const [saving, setSaving] = useState(false);
  // My own save makes the hub announce a new version, sometimes before the save's answer arrives.
  // While a save is in flight such news is ignored: a save by someone else would fail it with 412.
  const savingRef = useRef(false);
  const [note, setNote] = useState<{ kind: 'ok' | 'warn' | 'error'; text: string; list?: string[] } | null>(null);
  const live = useResource(() => api.cameras(), []);
  const refetchLive = useDebounced(() => live.reload(true), 400);
  const confirm = useConfirm();

  const load = useCallback(async () => {
    setLoadError(null);
    try {
      const body = await api.config();
      setBase(body);
      setDraft(draftOf(body));
    } catch (err) {
      setLoadError(err);
    }
  }, []);

  useEffect(() => {
    void load();
  }, [load]);

  const baseDraft = useMemo(() => (base ? draftOf(base) : null), [base]);
  const patch = useMemo(() => (baseDraft && draft ? camerasPatch(baseDraft, draft) : undefined), [baseDraft, draft]);
  const dirty = patch !== undefined;

  /** A newer version exists: take it, keeping my changes on top. */
  const rebase = useCallback(
    (fresh: ConfigBody, why: string) => {
      if (!baseDraft || !draft) return;
      const freshDraft = draftOf(fresh);
      const cams = rebaseCameras(baseDraft.cams, freshDraft.cams, draft.cams);
      const ids = new Set(cams.map((c) => c.id));
      const summaries: Record<string, string[]> = {};
      for (const id of Object.keys(freshDraft.summaries)) {
        const mine = draft.summaries[id];
        const theirs = freshDraft.summaries[id] ?? [];
        const changedByMe = mine !== undefined && !same(storedSummary({ cams: draft.cams, summaries: draft.summaries }, id), storedSummary(baseDraft, id));
        summaries[id] = (changedByMe ? mine : theirs).filter((cid) => ids.has(cid));
      }
      const next = { cams, summaries };
      setBase(fresh);
      setDraft(next);
      // Nothing of mine left to save (it was all in the newer version): no need to say anything.
      setNote(camerasPatch(freshDraft, next) ? { kind: 'warn', text: `${why} Your changes are kept on top of it; check them and save again.` } : null);
    },
    [baseDraft, draft],
  );

  useLive((signal) => {
    if (signal.t === 'still' || signal.t === 'event' || signal.t === 'resync') refetchLive();
    if (signal.t === 'config_changed') {
      refetchLive();
      if (base && signal.etag !== base.etag && !savingRef.current) {
        if (!dirty) void load();
        else void api.config().then((fresh) => rebase(fresh, 'The camera list was changed elsewhere (for example a new camera sent its first clip).'));
      }
    }
  });

  if (loadError) return <ErrorNotice error={loadError} retry={() => void load()} what="the cameras" />;
  if (!base || !draft || !baseDraft) return <Loading what="the cameras" />;

  const liveById = new Map((live.data?.cameras ?? []).map((c) => [c.id, c]));
  const displays = Object.keys(draft.summaries).map((id) => ({ id, name: base.config.esp_devices?.[id]?.name || id }));
  const displayName = (id: string) => displays.find((d) => d.id === id)?.name ?? id;
  const errors = rowErrors(draft.cams);
  const changes = describeChanges(baseDraft, draft, displayName);

  const setCams = (cams: CameraCfg[], summaries = draft.summaries) => {
    setNote(null);
    setDraft({ cams, summaries });
  };

  const update = (id: string, fields: Partial<CameraCfg>) => {
    const cams = draft.cams.map((c) => (c.id === id ? { ...c, ...fields } : c));
    let summaries = draft.summaries;
    if (fields.visible === false) {
      // A hidden camera gets no tile: take it off any display that lists cameras by hand.
      summaries = Object.fromEntries(Object.entries(draft.summaries).map(([d, list]) => [d, list.filter((cid) => cid !== id)]));
    }
    setCams(cams, summaries);
  };

  const move = (index: number, by: number) => {
    const to = index + by;
    if (to < 0 || to >= draft.cams.length) return;
    const cams = [...draft.cams];
    const [item] = cams.splice(index, 1);
    cams.splice(to, 0, item!);
    // Displays that list cameras by hand keep their set; it is stored in the new order.
    const summaries = Object.fromEntries(
      Object.keys(draft.summaries).map((d) => [d, summaryFor(cams, shownOn(draft.cams, draft.summaries[d] ?? []))]),
    );
    setCams(cams, summaries);
  };

  const toggleDisplay = (deviceId: string, camId: string) => {
    const ticked = shownOn(draft.cams, draft.summaries[deviceId] ?? []);
    if (ticked.has(camId)) ticked.delete(camId);
    else if (ticked.size < DISPLAY_TILES) ticked.add(camId);
    // An empty list means "automatic", which would put every camera back: keep at least one.
    if (ticked.size === 0) {
      setNote({ kind: 'warn', text: `${displayName(deviceId)} needs at least one camera; with none ticked it would show every camera again.` });
      return;
    }
    setCams(draft.cams, { ...draft.summaries, [deviceId]: summaryFor(draft.cams, ticked) });
  };

  const remove = (cam: CameraCfg) =>
    confirm.ask(
      `Remove ${cam.name}?`,
      <>
        <p>
          It goes from the display and this site. Its clips and events stay on the share, in <code>clips/{cam.id}</code>.
        </p>
        <p>
          If the camera still records, its next clip brings it back. To keep a working camera off the screens, untick <em>Show this camera</em>{' '}
          instead. To take a camera out of your Blink system, use the Blink app.
        </p>
      </>,
      'Remove',
      () =>
        setCams(
          draft.cams.filter((c) => c.id !== cam.id),
          Object.fromEntries(Object.entries(draft.summaries).map(([d, list]) => [d, list.filter((cid) => cid !== cam.id)])),
        ),
    );

  const save = async () => {
    if (!patch || errors.size || savingRef.current) return;
    savingRef.current = true;
    setSaving(true);
    setNote(null);
    try {
      const body = await api.patchConfig(patch, base.etag);
      setBase(body);
      setDraft(draftOf(body));
      setNote({ kind: 'ok', text: 'Saved. The display shows the change within a few seconds.' });
      live.reload(true);
    } catch (err) {
      if (err instanceof ApiError && err.status === 412) {
        rebase(await api.config(), 'Someone else saved a change first, so nothing was saved.');
      } else if (err instanceof ApiError && err.status === 422) {
        const list = err.body?.errors;
        setNote({ kind: 'error', text: describeError(err), list: Array.isArray(list) ? list.map((e) => `${e.loc}: ${e.msg}`) : undefined });
      } else {
        setNote({ kind: 'error', text: describeError(err) });
      }
    } finally {
      savingRef.current = false;
      setSaving(false);
    }
  };

  return (
    <div className="cameras-settings">
      <details className="card cam-help">
        <summary>Adding a new camera to Blink</summary>
        <ol>
          <li>
            In the <strong>Blink app</strong>, tap <strong>+</strong> (add a device), choose the camera type and scan the QR code on the camera (or type
            its serial number). Add it to the system that has your Sync Module. No Blink plan is needed.
          </li>
          <li>Give it the name you want in the Blink app. Clips are filed by that name.</li>
          <li>
            It appears here by itself: at once while the hub is signed in to Blink (System page), otherwise when the display uploads its first
            clip. Then set its name, kind and tile here.
          </li>
        </ol>
        <p className="muted small">
          If you rename a camera in the Blink app, the hub follows by itself while it is signed in to Blink. Without the sign-in, change{' '}
          <em>Name in the Blink app</em> here too, before its next clip; otherwise its clips start a new camera.
        </p>
      </details>

      {note && (
        <Notice kind={note.kind} onClose={() => setNote(null)}>
          {note.text}
          {note.list && (
            <ul className="plain">
              {note.list.slice(0, 8).map((l) => (
                <li key={l}>{l}</li>
              ))}
            </ul>
          )}
        </Notice>
      )}

      {draft.cams.length === 0 ? (
        <p className="empty">No cameras yet. Each camera appears when the display uploads its first clip, or add one below.</p>
      ) : (
        <div className="cam-list">
          {draft.cams.map((cam, i) => {
            return (
              <CameraRow
                key={cam.id}
                cam={cam}
                index={i}
                count={draft.cams.length}
                live={liveById.get(cam.id)}
                timeZone={timeZone}
                systemGain={base.config.system.live?.talk_gain_db ?? DEFAULT_TALK_GAIN_DB}
                displays={displays}
                onDisplay={(d) => shownOn(draft.cams, draft.summaries[d] ?? []).has(cam.id)}
                displayFull={(d) => shownOn(draft.cams, draft.summaries[d] ?? []).size >= DISPLAY_TILES}
                errors={errors.get(cam.id)}
                update={(fields) => update(cam.id, fields)}
                move={(by) => move(i, by)}
                toggleDisplay={(d) => toggleDisplay(d, cam.id)}
                remove={() => remove(cam)}
              />
            );
          })}
        </div>
      )}
      {displays.length > 0 && (
        <p className="muted small">
          Each display has {DISPLAY_TILES} tiles, filled in the order above. Until you untick one, a display shows the first {DISPLAY_TILES} cameras
          that are shown, and a new camera gets a free tile by itself.
        </p>
      )}

      <AddCamera cams={draft.cams} onAdd={(cam) => setCams([...draft.cams, cam])} />

      <div className={`savebar${dirty ? ' dirty' : ''}`}>
        <div className="savebar-text">
          {dirty ? (
            <details>
              <summary>
                {changes.length || 1} unsaved {changes.length === 1 ? 'change' : 'changes'}
                {errors.size > 0 && <span className="badge badge-bad">{errors.size} to fix</span>}
              </summary>
              <ul className="changes">
                {changes.map((c) => (
                  <li key={c}>{c}</li>
                ))}
              </ul>
            </details>
          ) : (
            <span className="muted">No unsaved changes.</span>
          )}
        </div>
        <div className="savebar-actions">
          <button type="button" className="btn" disabled={!dirty || saving} onClick={() => setCams(baseDraft.cams, baseDraft.summaries)}>
            Discard
          </button>
          <button type="button" className="btn btn-primary" disabled={!dirty || saving || errors.size > 0} onClick={() => void save()} data-testid="save-cameras">
            {saving ? 'Saving…' : 'Save'}
          </button>
        </div>
      </div>
      {confirm.dialog}
    </div>
  );
}
