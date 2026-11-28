import { useState, type FormEvent } from 'react';
import { api, describeError } from '../../api/endpoints';
import type { DeviceOp, DeviceWithKey } from '../../api/types';
import { DeviceCard } from '../../components/DeviceCard';
import { CopyButton, Dialog, ErrorNotice, Loading, Notice, useConfirm } from '../../components/ui';
import { useLive } from '../../state/live';
import { useSession } from '../../state/session';
import { useDebounced, useResource } from '../../state/useResource';

const ID_PATTERN = /^[A-Za-z0-9][A-Za-z0-9_-]{0,63}$/;

export const COMMANDS: { op: DeviceOp; label: string; help: string }[] = [
  { op: 'rescan', label: 'Look for new clips', help: 'Scan the card now and upload what is new.' },
  { op: 'usb_reconnect', label: 'Reconnect the drive', help: 'Disconnect and reconnect the drive to the Sync Module.' },
  { op: 'cleanup', label: 'Clean up the card', help: 'Delete clips the hub already holds, by the card settings.' },
  { op: 'reboot', label: 'Restart the display', help: 'The Sync Module sees the drive unplugged while it restarts.' },
];

function KeyDialog({ shown, onClose }: { shown: null | { id: string; key: string; fresh: boolean }; onClose: () => void }) {
  return (
    <Dialog
      open={shown !== null}
      title={shown?.fresh ? `Display ${shown.id} added` : `New key for ${shown?.id ?? ''}`}
      onClose={onClose}
      dismissable={false}
      actions={
        <button type="button" className="btn btn-primary" onClick={onClose}>
          I have noted the key
        </button>
      }
    >
      {shown && (
        <div className="key-box" data-testid="device-key">
          <p>
            Enter this key on the display. <strong>It is shown only now.</strong> The hub keeps no copy you can read; if it is lost, give the
            display a new key.
          </p>
          <p className="key">
            <code data-testid="device-key-value">{shown.key}</code> <CopyButton text={shown.key} label="Copy key" />
          </p>
          <p className="muted small">
            On the display also enter its id, <code>{shown.id}</code>, and the hub's address for displays (the device listener, port 8780 by
            default).
          </p>
          {!shown.fresh && <p className="muted small">The old key stopped working. The display is offline until it has the new one.</p>}
        </div>
      )}
    </Dialog>
  );
}

function CommandForm({ id, online }: { id: string; online: boolean }) {
  const [op, setOp] = useState<DeviceOp>('rescan');
  const [busy, setBusy] = useState(false);
  const [note, setNote] = useState<{ kind: 'ok' | 'error' | 'info'; text: string } | null>(null);
  const send = async () => {
    setBusy(true);
    setNote(null);
    try {
      const res = await api.sendCommand(id, op);
      setNote({ kind: 'ok', text: `Sent (command ${res.id}). The display's answer shows under “Recent command answers”.` });
    } catch (err) {
      setNote({ kind: 'error', text: describeError(err) });
    } finally {
      setBusy(false);
    }
  };
  const chosen = COMMANDS.find((c) => c.op === op);
  return (
    <div className="device-cmd">
      <label>
        Command
        <select value={op} onChange={(e) => setOp(e.target.value as DeviceOp)}>
          {COMMANDS.map((c) => (
            <option key={c.op} value={c.op}>
              {c.label}
            </option>
          ))}
        </select>
      </label>
      <button type="button" className="btn btn-small" onClick={send} disabled={busy}>
        {busy ? 'Sending…' : 'Send'}
      </button>
      <span className="muted small">{chosen?.help}{!online && ' The display is offline now.'}</span>
      {note && <Notice kind={note.kind}>{note.text}</Notice>}
    </div>
  );
}

export function Displays() {
  const { timeZone } = useSession();
  const devices = useResource(() => api.devices(), []);
  const refetch = useDebounced(() => devices.reload(true), 400);
  const [newId, setNewId] = useState('');
  const [newName, setNewName] = useState('');
  const [addError, setAddError] = useState<string | null>(null);
  const [busy, setBusy] = useState(false);
  const [key, setKey] = useState<null | { id: string; key: string; fresh: boolean }>(null);
  const [error, setError] = useState<string | null>(null);
  const confirm = useConfirm();

  useLive((s) => {
    if (s.t === 'device' || s.t === 'resync' || (s.t === 'event' && s.kind === 'system')) refetch();
  });

  const showKey = (res: DeviceWithKey, id: string, fresh: boolean) => setKey({ id: res.device?.id ?? id, key: res.key, fresh });

  const add = async (e: FormEvent) => {
    e.preventDefault();
    const id = newId.trim();
    if (!ID_PATTERN.test(id)) {
      setAddError('Use 1 to 64 letters, digits, - or _, starting with a letter or digit, for example display-2.');
      return;
    }
    setBusy(true);
    setAddError(null);
    try {
      const res = await api.addDevice(id, newName.trim() || null);
      showKey(res, id, true);
      setNewId('');
      setNewName('');
      devices.reload(true);
    } catch (err) {
      setAddError(describeError(err));
    } finally {
      setBusy(false);
    }
  };

  const rotate = (id: string) =>
    confirm.ask(`New key for ${id}?`, 'The old key stops working at once. The display is offline until you enter the new key on it.', 'Make a new key', async () => {
      setError(null);
      try {
        showKey(await api.rotateKey(id), id, false);
        devices.reload(true);
      } catch (err) {
        setError(describeError(err));
      }
    });

  const remove = (id: string) =>
    confirm.ask(`Remove ${id}?`, 'The display and its key are removed, with its settings. Its clips and events stay.', 'Remove', async () => {
      setError(null);
      try {
        await api.deleteDevice(id);
        devices.reload(true);
      } catch (err) {
        setError(describeError(err));
      }
    });

  return (
    <div>
      <form className="card add-device" onSubmit={add}>
        <h2>Add a display</h2>
        <div className="field-grid">
          <div className="field">
            <label htmlFor="new-device-id">Id</label>
            <input id="new-device-id" value={newId} onChange={(e) => setNewId(e.target.value)} placeholder="display-2" autoComplete="off" spellCheck={false} />
            <span className="field-help">Letters, digits, - and _. The display sends it with every request.</span>
          </div>
          <div className="field">
            <label htmlFor="new-device-name">Name (optional)</label>
            <input id="new-device-name" value={newName} onChange={(e) => setNewName(e.target.value)} placeholder="Hall display" maxLength={64} />
          </div>
        </div>
        <button type="submit" className="btn btn-primary" disabled={busy}>
          {busy ? 'Adding…' : 'Add display'}
        </button>
        {addError && <Notice kind="error">{addError}</Notice>}
      </form>

      {error && <Notice kind="error" onClose={() => setError(null)}>{error}</Notice>}
      {devices.error && !devices.data ? <ErrorNotice error={devices.error} retry={() => devices.reload(false)} what="the displays" /> : null}
      {!devices.data ? (
        devices.error ? null : <Loading what="displays" />
      ) : devices.data.devices.length === 0 ? (
        <p className="empty">No displays yet.</p>
      ) : (
        <div className="cards">
          {devices.data.devices.map((d) => (
            <DeviceCard key={d.id} device={d} timeZone={timeZone}>
              <CommandForm id={d.id} online={d.online} />
              <div className="actions">
                <button type="button" className="btn btn-small" onClick={() => rotate(d.id)}>
                  New key
                </button>
                <button type="button" className="btn btn-small btn-danger" onClick={() => remove(d.id)}>
                  Remove
                </button>
              </div>
            </DeviceCard>
          ))}
        </div>
      )}
      <KeyDialog shown={key} onClose={() => setKey(null)} />
      {confirm.dialog}
    </div>
  );
}
