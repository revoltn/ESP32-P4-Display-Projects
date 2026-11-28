// Settings, People (kents_plan_v02 2.2): who signs in through the proxy, their display name and their role.
// Stored as system.people in the configuration (one merge patch per change); webapp.users keeps working beside it.
// The hub validates again and enforces the roles; this page only makes the list readable.

import { useState, type FormEvent } from 'react';
import { ApiError } from '../../api/client';
import { describeError } from '../../api/endpoints';
import type { PersonCfg } from '../../api/types';
import { Badge, ErrorNotice, Loading, Notice, useConfirm } from '../../components/ui';
import { ROLES, ROLE_TEXT, type RoleName } from '../../lib/roles';
import { useConfigDoc } from '../../state/configDoc';
import { useSession } from '../../state/session';

const ID_PATTERN = /^[a-z0-9][a-z0-9_-]{0,63}$/;

interface Draft {
  /** The id being edited; null for a new person. */
  editing: string | null;
  id: string;
  name: string;
  logins: string;
  role: RoleName;
}

const EMPTY: Draft = { editing: null, id: '', name: '', logins: '', role: 'family' };

/** "Parent One" -> "parent-one": a starting id the admin may change. */
export function idFromName(name: string): string {
  return name
    .toLowerCase()
    .normalize('NFKD')
    .replace(/[^a-z0-9]+/g, '-')
    .replace(/^-+|-+$/g, '')
    .slice(0, 64);
}

export function splitLogins(text: string): string[] {
  return [...new Set(text.split(/[\s,;]+/).map((s) => s.trim()).filter(Boolean))];
}

/** Why the draft cannot be saved, in plain words; null when it can. Mirrors the hub's checks. */
export function personProblem(d: Draft, people: PersonCfg[]): string | null {
  const name = d.name.trim();
  if (!name) return 'Enter the name to show.';
  if (name.length > 40) return 'Keep the name to 40 characters.';
  if (!ID_PATTERN.test(d.id)) return "The id is lower-case letters, digits, '-' or '_', starting with a letter or digit.";
  if (people.some((p) => p.id === d.id && p.id !== d.editing)) return `The id “${d.id}” is taken.`;
  const logins = splitLogins(d.logins);
  if (logins.length === 0) return 'Enter at least one sign-in name: what the sign-in proxy sends for this person.';
  if (logins.length > 8) return 'At most 8 sign-in names per person.';
  for (const login of logins) {
    const owner = people.find((p) => p.id !== d.editing && p.logins.some((l) => l.toLowerCase() === login.toLowerCase()));
    if (owner) return `“${login}” already belongs to ${owner.name}.`;
  }
  return null;
}

export function People() {
  const cfg = useConfigDoc();
  const { me } = useSession();
  const [draft, setDraft] = useState<Draft>(EMPTY);
  const [busy, setBusy] = useState(false);
  const [note, setNote] = useState<{ kind: 'ok' | 'error'; text: string; list?: string[] } | null>(null);
  const confirm = useConfirm();

  if (cfg.error && !cfg.body) return <ErrorNotice error={cfg.error} retry={() => void cfg.reload()} what="the configuration" />;
  if (!cfg.body) return <Loading what="people" />;
  const people: PersonCfg[] = cfg.body.config.system.people ?? [];

  const save = async (next: PersonCfg[], done: string) => {
    setBusy(true);
    setNote(null);
    try {
      await cfg.mutate(() => ({ system: { people: next } }));
      setNote({ kind: 'ok', text: done });
      setDraft(EMPTY);
    } catch (err) {
      const list = err instanceof ApiError && err.status === 422 && Array.isArray(err.body?.errors)
        ? (err.body.errors as { loc: unknown; msg: string }[]).map((e) => `${String(e.loc)}: ${e.msg}`)
        : undefined;
      setNote({ kind: 'error', text: describeError(err), ...(list ? { list } : {}) });
    } finally {
      setBusy(false);
    }
  };

  const submit = (e: FormEvent) => {
    e.preventDefault();
    const problem = personProblem(draft, people);
    if (problem) return setNote({ kind: 'error', text: problem });
    const person: PersonCfg = { id: draft.id, name: draft.name.trim(), logins: splitLogins(draft.logins), role: draft.role };
    const next = draft.editing ? people.map((p) => (p.id === draft.editing ? person : p)) : [...people, person];
    void save(next, draft.editing ? `Saved ${person.name}.` : `Added ${person.name}.`);
  };

  const edit = (p: PersonCfg) => {
    setNote(null);
    setDraft({ editing: p.id, id: p.id, name: p.name, logins: p.logins.join(', '), role: (p.role ?? 'viewer') as RoleName });
  };

  const remove = (p: PersonCfg) =>
    confirm.ask(
      `Remove ${p.name}?`,
      'They keep any role the sign-in proxy or webapp.users gives them; without one they can no longer open the app.',
      'Remove',
      () => save(people.filter((x) => x.id !== p.id), `Removed ${p.name}.`),
    );

  const mine = (p: PersonCfg) => p.logins.some((l) => l.toLowerCase() === me.user.toLowerCase() || l.toLowerCase() === (me.email ?? '').toLowerCase());

  return (
    <div>
      <p className="muted">
        The people who sign in through the sign-in proxy, with the name the app shows for them and their role. A sign-in name is what
        the proxy sends: the user name or the e-mail address of the account. Roles: {ROLES.join(' < ')}; the highest one found for a
        person counts (the proxy's group, the per-user list in All settings, or this list).
      </p>
      <ul className="plain role-help">
        {ROLES.map((r) => (
          <li key={r} className="small muted">
            {ROLE_TEXT[r]}
          </li>
        ))}
      </ul>
      {note && (
        <Notice kind={note.kind} onClose={() => setNote(null)}>
          {note.text}
          {note.list && (
            <ul className="plain">
              {note.list.map((l) => (
                <li key={l}>{l}</li>
              ))}
            </ul>
          )}
        </Notice>
      )}
      {people.length === 0 ? (
        <p className="empty">No people listed yet. Until then, roles come from the sign-in proxy and webapp.users.</p>
      ) : (
        <ul className="people-list" data-testid="people-list">
          {people.map((p) => (
            <li key={p.id} data-testid={`person-${p.id}`}>
              <div>
                <strong>{p.name}</strong> <Badge tone={p.role === 'admin' ? 'info' : p.role === 'family' ? 'ok' : 'neutral'}>{p.role}</Badge>
                {mine(p) && <span className="muted small"> (you)</span>}
                <div className="muted small">
                  <code>{p.id}</code> · signs in as {p.logins.join(', ')}
                </div>
              </div>
              <div className="people-actions">
                <button type="button" className="btn btn-small" onClick={() => edit(p)} disabled={busy}>
                  Edit
                </button>
                <button type="button" className="btn btn-small btn-danger" onClick={() => remove(p)} disabled={busy}>
                  Remove
                </button>
              </div>
            </li>
          ))}
        </ul>
      )}
      <form className="card" onSubmit={submit} autoComplete="off" aria-labelledby="person-form-title">
        <h2 id="person-form-title">{draft.editing ? `Edit ${people.find((p) => p.id === draft.editing)?.name ?? draft.editing}` : 'Add a person'}</h2>
        <div className="field-grid">
          <div className="field">
            <label htmlFor="person-name">Name shown</label>
            <input
              id="person-name"
              value={draft.name}
              maxLength={40}
              onChange={(e) => {
                const name = e.target.value;
                setDraft((d) => ({ ...d, name, id: d.editing || (d.id && d.id !== idFromName(d.name)) ? d.id : idFromName(name) }));
              }}
            />
          </div>
          <div className="field">
            <label htmlFor="person-id">Id</label>
            <input id="person-id" value={draft.id} onChange={(e) => setDraft((d) => ({ ...d, id: e.target.value.trim() }))} spellCheck={false} />
          </div>
          <div className="field">
            <label htmlFor="person-logins">Sign-in names</label>
            <input
              id="person-logins"
              value={draft.logins}
              onChange={(e) => setDraft((d) => ({ ...d, logins: e.target.value }))}
              placeholder="user name, or e-mail address"
              spellCheck={false}
            />
          </div>
          <div className="field">
            <label htmlFor="person-role">Role</label>
            <select id="person-role" value={draft.role} onChange={(e) => setDraft((d) => ({ ...d, role: e.target.value as RoleName }))}>
              {ROLES.map((r) => (
                <option key={r} value={r}>
                  {r}
                </option>
              ))}
            </select>
          </div>
        </div>
        <p className="small muted">Separate several sign-in names with commas.</p>
        <div className="actions">
          <button type="submit" className="btn btn-primary" disabled={busy}>
            {busy ? 'Saving…' : draft.editing ? 'Save' : 'Add'}
          </button>
          {draft.editing && (
            <button type="button" className="btn" onClick={() => setDraft(EMPTY)} disabled={busy}>
              Cancel
            </button>
          )}
        </div>
      </form>
      {confirm.dialog}
    </div>
  );
}
