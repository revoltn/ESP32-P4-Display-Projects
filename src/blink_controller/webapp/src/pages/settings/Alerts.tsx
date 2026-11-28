import { useMemo, useState, type FormEvent } from 'react';
import { ApiError } from '../../api/client';
import { api, describeError } from '../../api/endpoints';
import type { AlertLabel, AlertRuleCfg, AlertTargetCfg, DetectorState } from '../../api/types';
import { ErrorNotice, Loading, Notice, useConfirm, Badge } from '../../components/ui';
import { LABELS, capitalize } from '../../lib/alerts';
import {
  SERVICES,
  initialValues,
  secretNameFor,
  serviceById,
  targetNameError,
  type ServiceDef,
  type ServiceId,
} from '../../lib/alertTargets';
import {
  DAYS,
  DAY_TEXT,
  TEMPLATE_HELP,
  TEMPLATE_NAMES,
  blankDraft,
  draftFromRule,
  freeRuleId,
  personAnywhereDraft,
  ruleFromDraft,
  ruleSummary,
  slugId,
  validateDraft,
  type DraftErrors,
  type RuleDraft,
} from '../../lib/alertRules';
import { formatTs } from '../../lib/time';
import { useAlerts } from '../../state/alerts';
import { useCameras } from '../../state/cameras';
import { useSession } from '../../state/session';
import { useConfigDoc } from '../../state/configDoc';

type Note = { kind: 'ok' | 'error' | 'info'; text: string; list?: string[] };

/** The hub's own words for a refused change: 422's list of {loc, msg}. */
function refusal(err: unknown): Note {
  if (err instanceof ApiError && err.status === 422) {
    const list = err.body?.errors;
    return {
      kind: 'error',
      text: describeError(err),
      list: Array.isArray(list) ? list.map((e) => `${String(e.loc).replace(/^body\./, '')}: ${e.msg}`) : undefined,
    };
  }
  return { kind: 'error', text: describeError(err) };
}

function NoteView({ note, onClose }: { note: Note | null; onClose: () => void }) {
  if (!note) return null;
  return (
    <Notice kind={note.kind} onClose={onClose}>
      {note.text}
      {note.list && (
        <ul className="plain">
          {note.list.map((l) => (
            <li key={l}>{l}</li>
          ))}
        </ul>
      )}
    </Notice>
  );
}

// ---- detector and rate ------------------------------------------------------------------------------

export function detectorText(d: DetectorState): string {
  if (d.state === 'ready') return 'The detector is working.';
  if (d.state === 'idle') return 'The detector starts when the next clip arrives.';
  const why =
    d.reason === 'no_model'
      ? 'its model file is not installed on the hub'
      : d.reason === 'no_opencv'
        ? 'its software is not installed on the hub'
        : d.reason === 'bad_model'
          ? 'its model file could not be loaded'
          : (d.reason ?? 'no reason given');
  return `The detector is not available: ${why}.`;
}

function Status({ rules }: { rules: AlertRuleCfg[] }) {
  const { state } = useAlerts();
  if (!state) return null;
  const needing = rules.filter((r) => r.enabled && r.labels.length > 0);
  const down = state.detector.state === 'unavailable';
  return (
    <section className="card" aria-labelledby="status-title" data-testid="alerts-status">
      <h2 id="status-title">Status</h2>
      <p data-testid="detector-line">
        {detectorText(state.detector)}{' '}
        <Badge tone={down ? 'bad' : state.detector.state === 'ready' ? 'ok' : 'neutral'}>{down ? 'unavailable' : state.detector.state}</Badge>
      </p>
      {down && needing.length > 0 && (
        <Notice kind="warn" title="These rules cannot fire until the detector works">
          {needing.map((r) => r.name || r.id).join(', ')} {needing.length === 1 ? 'looks' : 'look'} for a person, vehicle or animal. Without the detector the hub
          does not guess: nobody is told. Rules for any movement still work.
        </Notice>
      )}
      <p data-testid="rate-line">
        Messages sent to targets in the last hour: <strong>{state.rate.sent_last_hour}</strong> of {state.rate.max_per_hour}.{' '}
        {state.rate.limited && <Badge tone="warn">limit reached: more are held back</Badge>}
      </p>
    </section>
  );
}

// ---- targets -------------------------------------------------------------------------------------------

/** The form for a service: builds the address in the browser, stores it as a secret, never reads it back. */
export function TargetForm({
  existing,
  names,
  onDone,
  onCancel,
  addTarget,
}: {
  /** Set to replace the address of this target. */
  existing?: string;
  names: string[];
  onDone: (text: string) => void;
  onCancel: () => void;
  addTarget: (name: string, secret: string) => Promise<void>;
}) {
  const [name, setName] = useState(existing ?? '');
  const [serviceId, setServiceId] = useState<ServiceId>('telegram');
  const service: ServiceDef = serviceById(serviceId);
  const [values, setValues] = useState<Record<string, string>>(() => initialValues(serviceById('telegram')));
  const [errors, setErrors] = useState<Record<string, string>>({});
  const [busy, setBusy] = useState(false);
  const [problem, setProblem] = useState<Note | null>(null);

  const pick = (id: ServiceId) => {
    setServiceId(id);
    setValues(initialValues(serviceById(id)));
    setErrors({});
  };

  const submit = async (e: FormEvent) => {
    e.preventDefault();
    const next: Record<string, string> = {};
    if (!existing) {
      const nameError = targetNameError(name, names);
      if (nameError) next.name = nameError;
    }
    const built = service.build(values);
    if (!built.ok) next[built.field] = built.error;
    setErrors(next);
    if (Object.keys(next).length || !built.ok) return;
    setBusy(true);
    setProblem(null);
    const target = (existing ?? name).trim();
    try {
      await api.setSecret(secretNameFor(target), built.url);
      if (!existing) await addTarget(target, secretNameFor(target));
      setValues(initialValues(service)); // the address is not kept on the page
      onDone(existing ? `The address of “${target}” was replaced.` : `Target “${target}” added. Press “Send test” to check it.`);
    } catch (err) {
      setProblem(refusal(err));
    } finally {
      setBusy(false);
    }
  };

  return (
    <form className="card" onSubmit={submit} autoComplete="off" aria-label={existing ? `Replace the address of ${existing}` : 'Add a target'} noValidate>
      <h3>{existing ? `Replace the address of “${existing}”` : 'Add a target'}</h3>
      <NoteView note={problem} onClose={() => setProblem(null)} />
      <div className="field-grid">
        {!existing && (
          <div className={`field${errors.name ? ' invalid' : ''}`}>
            <label htmlFor="target-name">Name</label>
            <input id="target-name" value={name} onChange={(e) => setName(e.target.value)} placeholder="phone" spellCheck={false} aria-invalid={!!errors.name} />
            {errors.name && <p className="field-errors">{errors.name}</p>}
          </div>
        )}
        <div className="field">
          <label htmlFor="target-service">Service</label>
          <select id="target-service" value={serviceId} onChange={(e) => pick(e.target.value as ServiceId)}>
            {SERVICES.map((s) => (
              <option key={s.id} value={s.id}>
                {s.label}
              </option>
            ))}
          </select>
          <span className="field-help">{service.help}</span>
        </div>
        {service.fields.map((f) => (
          <div key={`${service.id}-${f.key}`} className={`field${errors[f.key] ? ' invalid' : ''}`}>
            <label htmlFor={`target-${f.key}`}>{f.label}</label>
            {f.type === 'select' ? (
              <select id={`target-${f.key}`} value={values[f.key] ?? ''} onChange={(e) => setValues({ ...values, [f.key]: e.target.value })}>
                {f.options!.map((o) => (
                  <option key={o.value} value={o.value}>
                    {o.label}
                  </option>
                ))}
              </select>
            ) : (
              <input
                id={`target-${f.key}`}
                type={f.type === 'password' ? 'password' : f.type === 'number' ? 'number' : 'text'}
                autoComplete={f.type === 'password' ? 'new-password' : 'off'}
                value={values[f.key] ?? ''}
                onChange={(e) => setValues({ ...values, [f.key]: e.target.value })}
                placeholder={f.placeholder}
                spellCheck={false}
                aria-invalid={!!errors[f.key]}
              />
            )}
            {f.help && <span className="field-help">{f.help}</span>}
            {errors[f.key] && <p className="field-errors">{errors[f.key]}</p>}
          </div>
        ))}
      </div>
      <p className="muted small">
        The address is built here and stored in the hub’s private secret store as <code>{secretNameFor((existing ?? name.trim()) || 'name')}</code>. It is never
        shown again.
      </p>
      <div className="actions">
        <button type="submit" className="btn btn-primary" disabled={busy}>
          {busy ? 'Saving…' : existing ? 'Replace address' : 'Add target'}
        </button>
        <button type="button" className="btn" onClick={onCancel}>
          Cancel
        </button>
      </div>
    </form>
  );
}

function Targets({ targets, rules, mutate }: { targets: AlertTargetCfg[]; rules: AlertRuleCfg[]; mutate: ReturnType<typeof useConfigDoc>['mutate'] }) {
  const alerts = useAlerts();
  const [form, setForm] = useState<null | { replace?: string }>(null);
  const [note, setNote] = useState<Note | null>(null);
  const [results, setResults] = useState<Record<string, { ok: boolean; text: string } | 'busy'>>({});
  const confirm = useConfirm();
  const secretSet = (n: string) => alerts.state?.targets.find((t) => t.name === n)?.secret_set;

  const addTarget = async (name: string, secret: string) => {
    await mutate((doc) => ({ system: { alert_targets: [...doc.system.alert_targets, { name, secret, enabled: true }] } }));
    alerts.refresh();
  };

  const test = async (name: string) => {
    setResults((r) => ({ ...r, [name]: 'busy' }));
    try {
      const res = await api.testTarget(name);
      setResults((r) => ({ ...r, [name]: { ok: res.ok, text: res.ok ? 'Sent. Look for it on the service.' : `Failed: ${res.error || 'no reason given'}` } }));
    } catch (err) {
      setResults((r) => ({ ...r, [name]: { ok: false, text: describeError(err) } }));
    }
  };

  const toggle = async (t: AlertTargetCfg) => {
    try {
      await mutate((doc) => ({ system: { alert_targets: doc.system.alert_targets.map((x) => (x.name === t.name ? { ...x, enabled: !t.enabled } : x)) } }));
      alerts.refresh();
    } catch (err) {
      setNote(refusal(err));
    }
  };

  const remove = (t: AlertTargetCfg) => {
    const using = rules.filter((r) => r.targets.includes(t.name));
    confirm.ask(
      `Remove the target “${t.name}”?`,
      <>
        <p>Its stored address is deleted too.</p>
        {using.length > 0 && (
          <p>
            These rules name it and will no longer send to it: <strong>{using.map((r) => r.name || r.id).join(', ')}</strong>. A rule left with no target sends to all
            remaining targets.
          </p>
        )}
      </>,
      'Remove',
      async () => {
        try {
          await mutate((doc) => ({
            system: {
              alert_targets: doc.system.alert_targets.filter((x) => x.name !== t.name),
              ...(using.length
                ? { alert_rules: doc.system.alert_rules.map((r) => (r.targets.includes(t.name) ? { ...r, targets: r.targets.filter((x) => x !== t.name) } : r)) }
                : {}),
            },
          }));
          await api.deleteSecret(t.secret).catch(() => undefined);
          setNote({ kind: 'ok', text: `Target “${t.name}” removed.` });
          alerts.refresh();
        } catch (err) {
          setNote(refusal(err));
        }
      },
    );
  };

  return (
    <section className="card" aria-labelledby="targets-title" data-testid="targets">
      <div className="card-head">
        <h2 id="targets-title">Targets</h2>
        <button type="button" className="btn btn-small" onClick={() => setForm({})}>
          Add a target
        </button>
      </div>
      <p className="muted small">Where external alerts go: a phone, a chat, an e-mail. The hub sends through Apprise. Alerts always show in the app and on the displays as well, if the rule says so.</p>
      <NoteView note={note} onClose={() => setNote(null)} />
      {targets.length === 0 ? (
        <p className="empty">No targets yet. Without one, alerts only show in this app and on the displays.</p>
      ) : (
        <ul className="target-list">
          {targets.map((t) => {
            const r = results[t.name];
            const stored = secretSet(t.name);
            return (
              <li key={t.name} data-testid="target">
                <div className="grow">
                  <strong>{t.name}</strong>{' '}
                  {!t.enabled && <Badge>off</Badge>}{' '}
                  {stored === undefined ? null : stored ? <Badge tone="ok">address stored</Badge> : <Badge tone="bad">address missing</Badge>}
                  {r && r !== 'busy' && (
                    <p className={`test-result ${r.ok ? 'ok' : 'bad'}`} role="status" data-testid="test-result">
                      {r.text}
                    </p>
                  )}
                </div>
                <button type="button" className="btn btn-small" onClick={() => void test(t.name)} disabled={r === 'busy' || stored === false}>
                  {r === 'busy' ? 'Sending…' : 'Send test'}
                </button>
                <button type="button" className="btn btn-small" onClick={() => setForm({ replace: t.name })}>
                  Replace address
                </button>
                <button type="button" className="btn btn-small" onClick={() => void toggle(t)}>
                  {t.enabled ? 'Turn off' : 'Turn on'}
                </button>
                <button type="button" className="btn btn-small btn-danger" onClick={() => remove(t)}>
                  Remove
                </button>
              </li>
            );
          })}
        </ul>
      )}
      {form && (
        <TargetForm
          key={form.replace ?? 'new'}
          existing={form.replace}
          names={targets.map((t) => t.name)}
          addTarget={addTarget}
          onCancel={() => setForm(null)}
          onDone={(text) => {
            setForm(null);
            setNote({ kind: 'ok', text });
            alerts.refresh();
          }}
        />
      )}
      {confirm.dialog}
    </section>
  );
}

// ---- rules ---------------------------------------------------------------------------------------------

function Chips<T extends string>({ label, options, value, onChange, text }: {
  label: string;
  options: { value: T; label: string }[];
  value: T[];
  onChange: (v: T[]) => void;
  text?: string;
}) {
  return (
    <div className="field" role="group" aria-label={label}>
      <span className="field-label">{label}</span>
      <div className="chips">
        {options.map((o) => {
          const on = value.includes(o.value);
          return (
            <button key={o.value} type="button" className={`chip${on ? ' chip-on' : ''}`} aria-pressed={on} onClick={() => onChange(on ? value.filter((x) => x !== o.value) : [...value, o.value])}>
              {o.label}
            </button>
          );
        })}
      </div>
      {text && <span className="field-help">{text}</span>}
    </div>
  );
}

export function RuleEditor({
  draft,
  isNew,
  cameras,
  targets,
  onSave,
  onCancel,
  serverNote,
  busy,
}: {
  draft: RuleDraft;
  isNew: boolean;
  cameras: { id: string; name: string }[];
  targets: string[];
  onSave: (d: RuleDraft) => void;
  onCancel: () => void;
  serverNote: Note | null;
  busy: boolean;
}) {
  const [d, setD] = useState(draft);
  const [shown, setShown] = useState<DraftErrors | null>(null);
  const set = (patch: Partial<RuleDraft>) => setD((prev) => ({ ...prev, ...patch }));
  const errors = useMemo(() => validateDraft(d), [d]);
  const err = shown ?? {};

  const submit = (e: FormEvent) => {
    e.preventDefault();
    setShown(errors);
    if (Object.keys(errors).length === 0) onSave(d);
  };

  return (
    <form className="card" onSubmit={submit} noValidate aria-label={isNew ? 'New rule' : `Edit rule ${draft.name}`} data-testid="rule-editor">
      <h3>{isNew ? 'New rule' : `Edit “${draft.name || draft.id}”`}</h3>
      <NoteView note={serverNote} onClose={() => undefined} />
      <div className="field-grid">
        <div className={`field${err.name ? ' invalid' : ''}`}>
          <label htmlFor="rule-name">Name</label>
          <input id="rule-name" value={d.name} onChange={(e) => set({ name: e.target.value })} maxLength={64} aria-invalid={!!err.name} />
          {err.name && <p className="field-errors">{err.name}</p>}
        </div>
        <div className="field field-check">
          <label className="check">
            <input type="checkbox" checked={d.enabled} onChange={(e) => set({ enabled: e.target.checked })} /> Rule is on
          </label>
        </div>
      </div>
      <Chips
        label="Cameras"
        options={cameras.map((c) => ({ value: c.id, label: c.name }))}
        value={d.cameras}
        onChange={(cameras) => set({ cameras })}
        text="None chosen = every camera."
      />
      <Chips<AlertLabel>
        label="What was seen"
        options={LABELS.map((l) => ({ value: l, label: capitalize(l) }))}
        value={d.labels}
        onChange={(labels) => set({ labels })}
        text="None chosen = any movement. A person, vehicle or animal needs the detector."
      />

      <fieldset className="field">
        <legend>When</legend>
        {d.windows.length === 0 && <p className="muted small">No window: the rule works at any time. Times are in the hub’s time zone.</p>}
        {d.windows.map((w, i) => (
          <div key={i} className="window-row" data-testid="window">
            <div className="chips" role="group" aria-label={`Days of window ${i + 1}`}>
              {DAYS.map((day) => {
                const on = w.days.includes(day);
                return (
                  <button
                    key={day}
                    type="button"
                    className={`chip${on ? ' chip-on' : ''}`}
                    aria-pressed={on}
                    onClick={() => set({ windows: d.windows.map((x, j) => (j === i ? { ...x, days: on ? x.days.filter((y) => y !== day) : [...x.days, day] } : x)) })}
                  >
                    {DAY_TEXT[day]}
                  </button>
                );
              })}
            </div>
            <label>
              From{' '}
              <input type="time" value={w.start} onChange={(e) => set({ windows: d.windows.map((x, j) => (j === i ? { ...x, start: e.target.value } : x)) })} />
            </label>
            <label>
              To{' '}
              <input type="time" value={w.end} onChange={(e) => set({ windows: d.windows.map((x, j) => (j === i ? { ...x, end: e.target.value } : x)) })} />
            </label>
            <button type="button" className="btn btn-small" onClick={() => set({ windows: d.windows.filter((_, j) => j !== i) })}>
              Remove window
            </button>
          </div>
        ))}
        {err.windows && <p className="field-errors">{err.windows}</p>}
        <p>
          <button type="button" className="btn btn-small" onClick={() => set({ windows: [...d.windows, { days: [...DAYS], start: '22:00', end: '06:00' }] })}>
            Add a time window
          </button>{' '}
          <span className="field-help">An end earlier than the start runs past midnight. Equal times mean the whole day.</span>
        </p>
      </fieldset>

      <div className="field-grid">
        <div className={`field${err.perCamera ? ' invalid' : ''}`}>
          <label htmlFor="rule-cool-cam">Cooldown for the same camera (seconds)</label>
          <input id="rule-cool-cam" inputMode="numeric" value={d.perCamera} onChange={(e) => set({ perCamera: e.target.value })} aria-invalid={!!err.perCamera} />
          {err.perCamera && <p className="field-errors">{err.perCamera}</p>}
        </div>
        <div className={`field${err.global ? ' invalid' : ''}`}>
          <label htmlFor="rule-cool-all">Cooldown across all cameras (seconds)</label>
          <input id="rule-cool-all" inputMode="numeric" value={d.global} onChange={(e) => set({ global: e.target.value })} aria-invalid={!!err.global} />
          <span className="field-help">0 = none. A short one stops a visit that crosses several cameras from alerting at each.</span>
          {err.global && <p className="field-errors">{err.global}</p>}
        </div>
      </div>

      <div className={`field${err.delivery ? ' invalid' : ''}`}>
        <span className="field-label">Tell</span>
        <div className="check-row">
          <label className="check">
            <input type="checkbox" checked={d.inApp} onChange={(e) => set({ inApp: e.target.checked })} /> The app and the displays
          </label>
          <label className="check">
            <input type="checkbox" checked={d.external} onChange={(e) => set({ external: e.target.checked })} /> Targets
          </label>
        </div>
        {err.delivery && <p className="field-errors">{err.delivery}</p>}
      </div>
      {d.external && (
        <Chips
          label="Which targets"
          options={targets.map((t) => ({ value: t, label: t }))}
          value={d.targets}
          onChange={(t) => set({ targets: t })}
          text={targets.length ? 'None chosen = all of them.' : 'There are no targets yet; add one above.'}
        />
      )}

      <div className={`field${err.title ? ' invalid' : ''}`}>
        <label htmlFor="rule-title">Title</label>
        <input id="rule-title" value={d.title} onChange={(e) => set({ title: e.target.value })} spellCheck={false} aria-invalid={!!err.title} aria-describedby="rule-names" />
        {err.title && <p className="field-errors">{err.title}</p>}
      </div>
      <details>
        <summary>Message text for targets</summary>
        <div className={`field${err.body ? ' invalid' : ''}`}>
          <label htmlFor="rule-body">Text of the message</label>
          <input id="rule-body" value={d.body} onChange={(e) => set({ body: e.target.value })} spellCheck={false} aria-invalid={!!err.body} />
          {err.body && <p className="field-errors">{err.body}</p>}
        </div>
      </details>
      <div id="rule-names" className="field-help">
        <p>
          Names you can use in the title and the text. The hub cuts the title at 96 characters.
        </p>
        <div className="placeholders">
          {TEMPLATE_NAMES.map((n) => (
            <button key={n} type="button" className="btn btn-small" title={TEMPLATE_HELP[n]} onClick={() => set({ title: `${d.title}{${n}}` })}>
              {`{${n}}`}
            </button>
          ))}
        </div>
      </div>

      <div className="actions">
        <button type="submit" className="btn btn-primary" disabled={busy} data-testid="save-rule">
          {busy ? 'Saving…' : isNew ? 'Add rule' : 'Save rule'}
        </button>
        <button type="button" className="btn" onClick={onCancel}>
          Cancel
        </button>
      </div>
    </form>
  );
}

function Rules({ rules, targets, mutate }: { rules: AlertRuleCfg[]; targets: AlertTargetCfg[]; mutate: ReturnType<typeof useConfigDoc>['mutate'] }) {
  const alerts = useAlerts();
  const { cameras, nameOf } = useCameras();
  const [editing, setEditing] = useState<null | { draft: RuleDraft; isNew: boolean; original: AlertRuleCfg | null }>(null);
  const [note, setNote] = useState<Note | null>(null);
  const [serverNote, setServerNote] = useState<Note | null>(null);
  const [busy, setBusy] = useState(false);
  const confirm = useConfirm();

  // A ready-made rule keeps its own id; a blank one takes its id from the name it is given.
  const startNew = (draft: RuleDraft) => {
    setServerNote(null);
    setEditing({ draft, isNew: true, original: null });
  };

  const save = async (d: RuleDraft) => {
    if (!editing) return;
    setBusy(true);
    setServerNote(null);
    try {
      await mutate((doc) => {
        const list = doc.system.alert_rules;
        const id = editing.isNew ? freeRuleId(editing.draft.id || slugId(d.name), list.map((r) => r.id)) : d.id;
        const rule = ruleFromDraft({ ...d, id }, editing.isNew ? null : (list.find((r) => r.id === id) ?? editing.original));
        return { system: { alert_rules: editing.isNew ? [...list, rule] : list.map((r) => (r.id === id ? rule : r)) } };
      });
      setEditing(null);
      setNote({ kind: 'ok', text: editing.isNew ? `Rule “${d.name}” added.` : `Rule “${d.name}” saved.` });
      alerts.refresh();
    } catch (err) {
      setServerNote(refusal(err));
    } finally {
      setBusy(false);
    }
  };

  const toggle = async (r: AlertRuleCfg) => {
    try {
      await mutate((doc) => ({ system: { alert_rules: doc.system.alert_rules.map((x) => (x.id === r.id ? { ...x, enabled: !r.enabled } : x)) } }));
    } catch (err) {
      setNote(refusal(err));
    }
  };

  const remove = (r: AlertRuleCfg) =>
    confirm.ask(`Remove the rule “${r.name || r.id}”?`, 'Alerts it would have sent stop. Past alerts stay in the event records.', 'Remove', async () => {
      try {
        await mutate((doc) => ({ system: { alert_rules: doc.system.alert_rules.filter((x) => x.id !== r.id) } }));
        setNote({ kind: 'ok', text: `Rule “${r.name || r.id}” removed.` });
      } catch (err) {
        setNote(refusal(err));
      }
    });

  const hasPerson = rules.some((r) => r.id === 'person-anywhere');
  return (
    <section className="card" aria-labelledby="rules-title" data-testid="rules">
      <div className="card-head">
        <h2 id="rules-title">Rules</h2>
        <div className="section-actions">
          {!hasPerson && (
            <button type="button" className="btn btn-small" onClick={() => startNew(personAnywhereDraft())}>
              Use “Person at any camera”
            </button>
          )}
          <button type="button" className="btn btn-small" onClick={() => startNew(blankDraft())}>
            Add a rule
          </button>
        </div>
      </div>
      <p className="muted small">
        A rule says which events are worth telling someone about. No rule exists until you add one; until then nothing is announced and nothing is sent.
      </p>
      <NoteView note={note} onClose={() => setNote(null)} />
      {rules.length === 0 ? (
        <p className="empty">No rules yet.</p>
      ) : (
        <ul className="rule-list">
          {rules.map((r) => (
            <li key={r.id} data-testid="rule">
              <div className="grow">
                <strong>{r.name || r.id}</strong> {!r.enabled && <Badge>off</Badge>}
                <p className="muted small">{ruleSummary(r, nameOf)}</p>
              </div>
              <button type="button" className="btn btn-small" onClick={() => { setServerNote(null); setEditing({ draft: draftFromRule(r), isNew: false, original: r }); }}>
                Edit
              </button>
              <button type="button" className="btn btn-small" onClick={() => void toggle(r)}>
                {r.enabled ? 'Turn off' : 'Turn on'}
              </button>
              <button type="button" className="btn btn-small btn-danger" onClick={() => remove(r)}>
                Remove
              </button>
            </li>
          ))}
        </ul>
      )}
      {editing && (
        <RuleEditor
          key={`${editing.isNew ? 'new' : editing.draft.id}`}
          draft={editing.draft}
          isNew={editing.isNew}
          cameras={cameras}
          targets={targets.map((t) => t.name)}
          onSave={(d) => void save(d)}
          onCancel={() => setEditing(null)}
          serverNote={serverNote}
          busy={busy}
        />
      )}
      {confirm.dialog}
    </section>
  );
}

// ---- snooze --------------------------------------------------------------------------------------------

const SNOOZES = [
  { minutes: 30, label: '30 minutes' },
  { minutes: 60, label: '1 hour' },
  { minutes: 240, label: '4 hours' },
];

function Snooze({ rules }: { rules: AlertRuleCfg[] }) {
  const alerts = useAlerts();
  const { timeZone } = useSession();
  const { cameras, nameOf } = useCameras();
  const [scope, setScope] = useState('all');
  const [note, setNote] = useState<Note | null>(null);
  const snoozes = alerts.state?.snoozes ?? [];
  const scopeText = (s: string) =>
    s === 'all' ? 'All alerts' : s.startsWith('camera:') ? `Camera ${nameOf(s.slice(7))}` : s.startsWith('rule:') ? `Rule ${rules.find((r) => r.id === s.slice(5))?.name || s.slice(5)}` : s;

  const snooze = async (minutes: number) => {
    try {
      await api.snooze(scope, minutes);
      setNote({ kind: 'ok', text: `${scopeText(scope)} held back for ${SNOOZES.find((s) => s.minutes === minutes)?.label}.` });
      alerts.refresh();
    } catch (err) {
      setNote(refusal(err));
    }
  };
  const clear = async (s: string) => {
    try {
      await api.unsnooze(s);
      setNote({ kind: 'ok', text: `${scopeText(s)} no longer held back.` });
    } catch (err) {
      // already ended: the list is stale, not the person's problem
      if (!(err instanceof ApiError && err.status === 404)) setNote(refusal(err));
    }
    alerts.refresh();
  };

  return (
    <section className="card" aria-labelledby="snooze-title" data-testid="snooze">
      <h2 id="snooze-title">Snooze</h2>
      <p className="muted small">While snoozed, matching alerts are held back (they still appear on the event, marked “snoozed”). Family members and admins may snooze or end a snooze.</p>
      <NoteView note={note} onClose={() => setNote(null)} />
      <div className="snooze-row">
        <label htmlFor="snooze-scope">Hold back</label>
        <select id="snooze-scope" value={scope} onChange={(e) => setScope(e.target.value)}>
          <option value="all">All alerts</option>
          {cameras.map((c) => (
            <option key={c.id} value={`camera:${c.id}`}>
              Camera: {c.name}
            </option>
          ))}
          {rules.map((r) => (
            <option key={r.id} value={`rule:${r.id}`}>
              Rule: {r.name || r.id}
            </option>
          ))}
        </select>
        {SNOOZES.map((s) => (
          <button key={s.minutes} type="button" className="btn btn-small" onClick={() => void snooze(s.minutes)}>
            {s.label}
          </button>
        ))}
        <button type="button" className="btn btn-small" onClick={() => void clear(scope)} disabled={!snoozes.some((s) => s.scope === scope)}>
          Clear
        </button>
      </div>
      {snoozes.length > 0 && (
        <ul className="plain" data-testid="snoozes">
          {snoozes.map((s) => (
            <li key={s.scope}>
              <strong>{scopeText(s.scope)}</strong> until {formatTs(s.until, timeZone)}, by {s.by_name ?? s.by}{' '}
              <button type="button" className="btn-link" onClick={() => void clear(s.scope)}>
                End now
              </button>
            </li>
          ))}
        </ul>
      )}
    </section>
  );
}

// ---- the page --------------------------------------------------------------------------------------------

export function Alerts() {
  const cfg = useConfigDoc();
  const alerts = useAlerts();
  if (cfg.error && !cfg.body) return <ErrorNotice error={cfg.error} retry={() => void cfg.reload()} what="the configuration" />;
  if (!cfg.body) return <Loading what="alert settings" />;
  const system = cfg.body.config.system;
  return (
    <div className="alerts-settings">
      <p className="muted">
        Alerts tell you about events that matter, in the app, on the displays and through targets such as a phone or chat. A <strong>rule</strong> picks the events; a{' '}
        <strong>target</strong> is where an external message goes.
      </p>
      {!alerts.state && <Notice kind="info">The hub did not report its alert state, so the status and snooze figures are not shown. Targets and rules still work.</Notice>}
      <Status rules={system.alert_rules} />
      <Targets targets={system.alert_targets} rules={system.alert_rules} mutate={cfg.mutate} />
      <Rules rules={system.alert_rules} targets={system.alert_targets} mutate={cfg.mutate} />
      <Snooze rules={system.alert_rules} />
    </div>
  );
}
