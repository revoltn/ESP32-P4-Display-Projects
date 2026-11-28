import { useCallback, useEffect, useMemo, useRef, useState } from 'react';
import { ApiError } from '../../api/client';
import { api, describeError } from '../../api/endpoints';
import type { ConfigBody, ConfigDoc, JsonSchema } from '../../api/types';
import { ObjectFields, SchemaForm, type FormHints } from '../../components/SchemaForm';
import { ErrorNotice, Loading, Notice } from '../../components/ui';
import { applyMergePatch, diffMergePatch, listChanges, setPath, type Change } from '../../lib/mergePatch';
import { errorMap, errorsUnder, labelFor, validate, type FieldError } from '../../lib/schema';
import { useLive } from '../../state/live';

type Tab = 'system' | 'esp_devices' | 'webapp';
const TABS: Tab[] = ['system', 'esp_devices', 'webapp'];

function withoutVersion(doc: unknown): Record<string, unknown> {
  const { version: _v, ...rest } = (doc ?? {}) as Record<string, unknown>;
  return rest;
}

function zoneNames(): string[] {
  try {
    const list = (Intl as unknown as { supportedValuesOf?: (k: string) => string[] }).supportedValuesOf?.('timeZone');
    return list ?? [];
  } catch {
    return [];
  }
}

function show(v: unknown): string {
  if (v === undefined) return '(default)';
  if (typeof v === 'string') return v === '' ? '(empty)' : v;
  return JSON.stringify(v);
}

export function ChangeList({ changes, limit = 50 }: { changes: Change[]; limit?: number }) {
  return (
    <ul className="changes">
      {changes.slice(0, limit).map((c) => (
        <li key={c.path}>
          <code>{c.path}</code>: <span className="before">{show(c.before)}</span> → <span className="after">{show(c.after)}</span>
        </li>
      ))}
      {changes.length > limit && <li className="muted">and {changes.length - limit} more</li>}
    </ul>
  );
}

/** The state of the editor, kept apart from React so the 412 path is easy to follow and test. */
export interface EditorState {
  base: ConfigBody;
  draft: ConfigDoc;
}

/** After a 412 or a newer version: show the hub's version, and keep my patch to put back on request. */
export function rebase(fresh: ConfigBody, myPatch: unknown): { state: EditorState; pending: unknown } {
  return { state: { base: fresh, draft: structuredClone(fresh.config) }, pending: myPatch };
}

export function reapply(state: EditorState, pending: unknown): EditorState {
  return { ...state, draft: applyMergePatch(state.base.config, pending) as ConfigDoc };
}

export function ConfigEditor() {
  const [schema, setSchema] = useState<JsonSchema | null>(null);
  const [state, setState] = useState<EditorState | null>(null);
  const [loadError, setLoadError] = useState<unknown>(null);
  const [tab, setTab] = useState<Tab>('system');
  const [saving, setSaving] = useState(false);
  const [saved, setSaved] = useState<string | null>(null);
  const [saveError, setSaveError] = useState<unknown>(null);
  const [serverErrors, setServerErrors] = useState<FieldError[]>([]);
  const [conflict, setConflict] = useState<null | { pending: unknown; changes: Change[]; why: 'conflict' | 'newer' }>(null);
  const [newerEtag, setNewerEtag] = useState<string | null>(null);
  const [rejected, setRejected] = useState<string[] | null>(null);
  // The hub announces my own save too, sometimes before the save's answer arrives; ignore that.
  // A save by someone else meanwhile would fail mine with 412 anyway.
  const savingRef = useRef(false);

  const load = useCallback(async () => {
    setLoadError(null);
    try {
      const [s, body] = await Promise.all([api.configSchema(), api.config()]);
      setSchema(s);
      setState({ base: body, draft: structuredClone(body.config) });
      setNewerEtag(null);
    } catch (err) {
      setLoadError(err);
    }
  }, []);

  useEffect(() => {
    void load();
  }, [load]);

  const patch = useMemo(() => (state ? diffMergePatch(withoutVersion(state.base.config), withoutVersion(state.draft)) : undefined), [state]);
  const changes = useMemo(() => (state ? listChanges(withoutVersion(state.base.config), withoutVersion(state.draft)) : []), [state]);
  const clientErrors = useMemo(() => (state && schema ? validate(state.draft, schema, schema) : []), [state, schema]);
  const errors = useMemo(() => errorMap([...clientErrors, ...serverErrors]), [clientErrors, serverErrors]);
  const dirty = patch !== undefined;

  /** Someone else saved: show their version; my changes can be put back on top. */
  const takeNewer = useCallback(
    async (why: 'conflict' | 'newer', fresh?: ConfigBody) => {
      if (!state) return;
      const body = fresh ?? (await api.config());
      const myPatch = diffMergePatch(withoutVersion(state.base.config), withoutVersion(state.draft));
      const next = rebase(body, myPatch);
      setState(next.state);
      setServerErrors([]);
      setNewerEtag(null);
      setConflict(myPatch === undefined ? null : { pending: next.pending, changes, why });
    },
    [state, changes],
  );

  useLive((signal) => {
    if (signal.t === 'config_changed' && state && signal.etag !== state.base.etag && !savingRef.current) {
      if (!dirty) {
        void api.config().then((body) => {
          setState({ base: body, draft: structuredClone(body.config) });
          setSaved(`Updated to version ${body.version}, saved elsewhere.`);
        });
      } else {
        setNewerEtag(signal.etag);
      }
    } else if (signal.t === 'config_rejected') {
      setRejected(signal.errors);
    } else if (signal.t === 'resync' && !dirty) {
      void load();
    }
  });

  if (loadError) return <ErrorNotice error={loadError} retry={() => void load()} what="the configuration" />;
  if (!schema || !state) return <Loading what="the configuration" />;

  const onChange = (path: (string | number)[], value: unknown) => {
    setSaved(null);
    setSaveError(null);
    const key = path.join('.');
    setServerErrors((errs) => errs.filter((e) => e.path !== key && !e.path.startsWith(`${key}.`)));
    setState((s) => (s ? { ...s, draft: setPath(s.draft, path, value) as ConfigDoc } : s));
  };

  const save = async () => {
    if (!dirty || clientErrors.length || savingRef.current) return;
    savingRef.current = true;
    setSaving(true);
    setSaved(null);
    setSaveError(null);
    setServerErrors([]);
    try {
      const body = await api.patchConfig(patch as Record<string, unknown>, state.base.etag);
      setState({ base: body, draft: structuredClone(body.config) });
      setConflict(null);
      setNewerEtag(null);
      setSaved(`Saved. The configuration is now version ${body.version}.`);
    } catch (err) {
      if (err instanceof ApiError && err.status === 412) {
        await takeNewer('conflict');
      } else if (err instanceof ApiError && err.status === 422) {
        const list = err.body?.errors;
        setServerErrors(Array.isArray(list) && list.length ? list.map((e) => ({ path: String(e.loc), msg: e.msg })) : [{ path: '(document)', msg: err.detail }]);
        setSaveError(err);
      } else {
        setSaveError(err);
      }
    } finally {
      savingRef.current = false;
      setSaving(false);
    }
  };

  const hints: FormHints = {
    suggestions: { 'system.timezone': zoneNames() },
    fixedKeys: { esp_devices: 'Displays are added and removed on the Displays tab, which also creates their keys.' },
  };
  const tabSchema = schema.properties?.[tab] ?? {};
  const allErrors = [...clientErrors, ...serverErrors];

  return (
    <div className="config-editor">
      <p className="muted">
        Version {state.base.version}. Changes reach the displays and every open page as soon as they are saved.
      </p>
      {state.base.rejection && (
        <Notice kind="warn" title="A hand edit of config.json was refused.">
          The hub runs on this version until the file is fixed: {state.base.rejection.errors.slice(0, 3).map((e) => `${e.loc}: ${e.msg}`).join('; ')}
        </Notice>
      )}
      {rejected && (
        <Notice kind="warn" title="A hand edit of config.json was just refused." onClose={() => setRejected(null)}>
          {rejected.slice(0, 3).join('; ')}
        </Notice>
      )}
      {conflict && (
        <Notice kind="warn" title={conflict.why === 'conflict' ? 'Someone else saved first.' : 'You loaded the newer version.'} onClose={() => setConflict(null)}>
          <p>
            The page now shows version {state.base.version}, as saved elsewhere. Your changes were not saved:
          </p>
          <ChangeList changes={conflict.changes} limit={8} />
          <div className="actions">
            <button
              type="button"
              className="btn btn-primary"
              onClick={() => {
                setState(reapply(state, conflict.pending));
                setConflict(null);
              }}
            >
              Put my changes back
            </button>
            <button type="button" className="btn" onClick={() => setConflict(null)}>
              Drop my changes
            </button>
          </div>
        </Notice>
      )}
      {newerEtag && !conflict && (
        <Notice kind="warn" title="Someone else saved a newer version.">
          Saving now would fail. Load the newer version first; you can put your changes back on top.{' '}
          <button type="button" className="btn btn-small" onClick={() => void takeNewer('newer')}>
            Load the newer version
          </button>
        </Notice>
      )}
      {saved && <Notice kind="ok" onClose={() => setSaved(null)}>{saved}</Notice>}
      {saveError ? (
        <Notice kind="error" title={describeError(saveError)}>
          {serverErrors.length > 0 && (
            <ul className="plain">
              {serverErrors.slice(0, 10).map((e, i) => (
                <li key={i}>
                  <code>{e.path}</code>: {e.msg}
                </li>
              ))}
            </ul>
          )}
        </Notice>
      ) : null}

      <div className="tabs" role="tablist" aria-label="Configuration parts">
        {TABS.map((t) => {
          const n = errorsUnder(errors, [t]);
          return (
            <button key={t} type="button" role="tab" aria-selected={tab === t} className={`tab${tab === t ? ' active' : ''}`} onClick={() => setTab(t)}>
              {labelFor(t)}
              {n > 0 && <span className="badge badge-bad">{n}</span>}
            </button>
          );
        })}
      </div>

      <SchemaForm root={schema} errors={errors} onChange={onChange} hints={hints}>
        <div className="form" role="tabpanel">
          {tab === 'esp_devices' ? (
            <EspDevices schema={tabSchema} value={state.draft.esp_devices} />
          ) : (
            <ObjectFields schema={tabSchema} path={[tab]} value={state.draft[tab]} depth={0} />
          )}
        </div>
      </SchemaForm>

      <div className={`savebar${dirty ? ' dirty' : ''}`}>
        <div className="savebar-text">
          {dirty ? (
            <details>
              <summary>
                {changes.length} unsaved {changes.length === 1 ? 'change' : 'changes'}
                {allErrors.length > 0 && <span className="badge badge-bad">{allErrors.length} to fix</span>}
              </summary>
              <ChangeList changes={changes} />
            </details>
          ) : (
            <span className="muted">No unsaved changes.</span>
          )}
        </div>
        <div className="savebar-actions">
          <button
            type="button"
            className="btn"
            disabled={!dirty || saving}
            onClick={() => {
              setState({ ...state, draft: structuredClone(state.base.config) });
              setServerErrors([]);
              setSaveError(null);
            }}
          >
            Discard
          </button>
          <button type="button" className="btn btn-primary" disabled={!dirty || saving || clientErrors.length > 0} onClick={() => void save()} data-testid="save-config">
            {saving ? 'Saving…' : 'Save'}
          </button>
        </div>
      </div>
    </div>
  );
}

function EspDevices({ schema, value }: { schema: JsonSchema; value: unknown }) {
  // The map of displays, one section each; adding and removing happens on the Displays tab.
  const entries = Object.entries((value ?? {}) as Record<string, unknown>);
  const valueSchema = Object.values(schema.patternProperties ?? {})[0] ?? {};
  if (entries.length === 0) return <p className="muted">No displays yet. Add one on the Displays tab.</p>;
  return (
    <>
      <p className="field-help">One entry per display. Add and remove displays on the Displays tab, which also creates their keys.</p>
      {entries.map(([id, entry]) => (
        <details className="section depth-0" key={id} open={entries.length === 1 || undefined}>
          <summary>
            <span className="section-label">{id}</span>
          </summary>
          <div className="section-body">
            <ObjectFields schema={valueSchema} path={['esp_devices', id]} value={entry} depth={0} />
          </div>
        </details>
      ))}
    </>
  );
}
