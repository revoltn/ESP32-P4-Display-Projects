import { useState, type FormEvent } from 'react';
import { api, describeError } from '../../api/endpoints';
import { ErrorNotice, Loading, Notice, useConfirm } from '../../components/ui';
import { useResource } from '../../state/useResource';

const NAME_PATTERN = /^[A-Za-z0-9_.-]{1,64}$/;

export function Secrets() {
  const secrets = useResource(() => api.secrets(), []);
  const [name, setName] = useState('');
  const [value, setValue] = useState('');
  const [busy, setBusy] = useState(false);
  const [note, setNote] = useState<{ kind: 'ok' | 'error'; text: string } | null>(null);
  const confirm = useConfirm();

  const save = async (e: FormEvent) => {
    e.preventDefault();
    const n = name.trim();
    if (!NAME_PATTERN.test(n)) return setNote({ kind: 'error', text: "Use 1 to 64 letters, digits, '.', '-' or '_' for the name." });
    if (!value) return setNote({ kind: 'error', text: 'Enter the value.' });
    setBusy(true);
    setNote(null);
    try {
      await api.setSecret(n, value);
      setValue('');
      setName('');
      setNote({ kind: 'ok', text: `Stored “${n}”. Its value cannot be read back.` });
      secrets.reload(true);
    } catch (err) {
      setNote({ kind: 'error', text: describeError(err) });
    } finally {
      setBusy(false);
    }
  };

  const remove = (n: string) =>
    confirm.ask(`Delete the secret “${n}”?`, 'Alert targets that name it stop working until it is stored again.', 'Delete', async () => {
      try {
        await api.deleteSecret(n);
        setNote({ kind: 'ok', text: `Deleted “${n}”.` });
        secrets.reload(true);
      } catch (err) {
        setNote({ kind: 'error', text: describeError(err) });
      }
    });

  return (
    <div>
      <p className="muted">
        Secrets are values such as an Apprise address with its token. They are kept in the hub's private folder, never on the share, and
        are never shown again after they are stored. Alert targets refer to them by name.
      </p>
      {note && <Notice kind={note.kind} onClose={() => setNote(null)}>{note.text}</Notice>}
      {secrets.error && !secrets.data ? <ErrorNotice error={secrets.error} retry={() => secrets.reload(false)} what="the secrets" /> : null}
      {!secrets.data ? (
        secrets.error ? null : <Loading />
      ) : (
        <>
          {secrets.data.missing.length > 0 && (
            <Notice kind="warn" title="Alert targets name secrets that are not stored:">
              {secrets.data.missing.map((m) => (
                <button key={m} type="button" className="btn-link" onClick={() => setName(m)}>
                  {m}
                </button>
              ))}
            </Notice>
          )}
          {secrets.data.names.length === 0 ? (
            <p className="empty">No secrets stored.</p>
          ) : (
            <ul className="secret-list" data-testid="secret-list">
              {secrets.data.names.map((n) => (
                <li key={n}>
                  <code>{n}</code> <span className="muted">stored, hidden</span>
                  <button type="button" className="btn btn-small btn-danger" onClick={() => remove(n)}>
                    Delete
                  </button>
                </li>
              ))}
            </ul>
          )}
        </>
      )}
      <form className="card" onSubmit={save} autoComplete="off">
        <h2>Store a secret</h2>
        <p className="muted small">Storing a name that exists replaces its value.</p>
        <div className="field-grid">
          <div className="field">
            <label htmlFor="secret-name">Name</label>
            <input id="secret-name" value={name} onChange={(e) => setName(e.target.value)} placeholder="apprise_slack" spellCheck={false} />
          </div>
          <div className="field">
            <label htmlFor="secret-value">Value</label>
            <input
              id="secret-value"
              type="password"
              autoComplete="new-password"
              value={value}
              onChange={(e) => setValue(e.target.value)}
              maxLength={2000}
              spellCheck={false}
            />
          </div>
        </div>
        <button type="submit" className="btn btn-primary" disabled={busy}>
          {busy ? 'Storing…' : 'Store'}
        </button>
      </form>
      {confirm.dialog}
    </div>
  );
}
