import { useState } from 'react';
import { api, describeError, type BlinkLoginStart } from '../api/endpoints';
import type { BlinkDescription, BlinkState } from '../api/types';
import { blinkStateText } from '../lib/format';
import { formatTs } from '../lib/time';
import { useSession } from '../state/session';
import { Badge, Notice, useConfirm } from './ui';

const URL_KEYS = ['url', 'auth_url', 'authorize_url', 'login_url', 'redirect_url', 'sign_in_url'];
const CALLBACK = 'https://applinks.blink.com/signin/callback';

/** The sign-in address in the hub's answer to /blink/login/start (the contract leaves its shape open). */
export function signInUrl(data: Record<string, unknown>): string | null {
  const isWeb = (v: unknown): v is string => typeof v === 'string' && /^https:\/\//i.test(v);
  for (const key of URL_KEYS) if (isWeb(data[key])) return data[key];
  for (const value of Object.values(data)) if (isWeb(value)) return value;
  return null;
}

export function blinkExplain(blink: BlinkDescription): string {
  switch (blink.state) {
    case 'ok':
      return 'The hub is signed in to Blink and keeps the session alive by itself. It reads camera status every couple of minutes.';
    case 'needs_login':
      if (blink.verification) return 'Blink wants a PIN before the new sign-in works. Ask for it below, then type it in.';
      if (blink.signed_in === false) return 'The hub is not signed in to Blink yet. Clips, stills and events work without it; camera status and snapshots need it.';
      return 'The Blink session has ended. An admin needs to sign in again. The hub never signs in on its own.';
    case 'unreachable':
      return 'The hub cannot reach Blink right now and keeps trying gently.';
    case 'not_configured':
      return 'This hub has no Blink client yet. Clips, stills and events work without it. Camera status, snapshots, live view and arming need it.';
  }
}

const CAP_NAMES: Record<string, string> = { snapshot: 'Snapshots', live: 'Live view', talk: 'Talk', arm: 'Arm and disarm' };

function tone(state: BlinkState): 'ok' | 'neutral' | 'warn' {
  return state === 'ok' ? 'ok' : state === 'not_configured' ? 'neutral' : 'warn';
}

function PinStep({ blink, onChanged }: { blink: BlinkDescription; onChanged: () => void }) {
  const [pin, setPin] = useState('');
  const [busy, setBusy] = useState<'send' | 'check' | null>(null);
  const [note, setNote] = useState<{ kind: 'ok' | 'error'; text: string } | null>(null);
  const run = async (what: 'send' | 'check') => {
    setBusy(what);
    setNote(null);
    try {
      if (what === 'send') {
        await api.blinkPinSend();
        setNote({ kind: 'ok', text: 'Blink is sending the PIN by text message or e-mail.' });
      } else {
        const out = await api.blinkPin(pin.trim());
        setPin('');
        setNote({ kind: 'ok', text: `Done. Blink: ${blinkStateText(out.state)}.` });
        onChanged();
      }
    } catch (err) {
      setNote({ kind: 'error', text: describeError(err) });
    } finally {
      setBusy(null);
    }
  };
  return (
    <div className="card pin-step" data-testid="blink-pin">
      <h3>Blink wants a PIN</h3>
      <p className="muted small">
        Blink asks for a one-time PIN the first time a new device signs in ({blink.verification === 'account' ? 'account check' : 'this hub is the new device'}).
      </p>
      <div className="actions">
        <button type="button" className="btn" onClick={() => void run('send')} disabled={busy !== null}>
          {busy === 'send' ? 'Asking…' : 'Send me the PIN'}
        </button>
      </div>
      <label className="field">
        <span>PIN</span>
        <input
          inputMode="numeric"
          autoComplete="one-time-code"
          pattern="[0-9]*"
          maxLength={10}
          value={pin}
          onChange={(e) => setPin(e.target.value.replace(/\D/g, ''))}
          placeholder="123456"
        />
      </label>
      <div className="actions">
        <button type="button" className="btn btn-primary" onClick={() => void run('check')} disabled={busy !== null || pin.trim().length < 4}>
          {busy === 'check' ? 'Checking…' : 'Confirm PIN'}
        </button>
      </div>
      {note && <Notice kind={note.kind}>{note.text}</Notice>}
    </div>
  );
}

function SignIn({ onChanged }: { onChanged: () => void }) {
  const [start, setStart] = useState<BlinkLoginStart | null>(null);
  const [callbackUrl, setCallbackUrl] = useState('');
  const [busy, setBusy] = useState<'start' | 'complete' | null>(null);
  const [result, setResult] = useState<{ kind: 'ok' | 'info' | 'error'; text: string } | null>(null);

  const begin = async () => {
    setBusy('start');
    setResult(null);
    try {
      setStart(await api.blinkLoginStart());
    } catch (err) {
      setStart(null);
      setResult({ kind: 'error', text: describeError(err) });
    } finally {
      setBusy(null);
    }
  };

  const finish = async () => {
    setBusy('complete');
    setResult(null);
    try {
      const out = await api.blinkLoginComplete(callbackUrl.trim());
      if (out.kind === 'done') {
        setResult({
          kind: 'ok',
          text: out.blink.verification ? 'Signed in. Blink now wants a PIN: see below.' : `Done. Blink: ${blinkStateText(out.blink.state)}.`,
        });
        setCallbackUrl('');
        setStart(null);
        onChanged();
      } else {
        setResult({ kind: 'info', text: out.reason === 'blink_not_configured' ? 'The hub cannot finish a sign-in: it has no Blink client installed yet.' : out.detail });
      }
    } catch (err) {
      setResult({ kind: 'error', text: describeError(err) });
    } finally {
      setBusy(null);
    }
  };

  const url = start?.kind === 'started' ? signInUrl(start.data) : null;
  return (
    <div className="signin" data-testid="blink-signin">
      <h3>Sign in to Blink</h3>
      <p className="muted small">
        You sign in on Blink's own page, including the code Blink sends you. This page never sees your Blink password and never talks to Blink;
        the hub does. Use a computer's browser, best a private window: on a phone with the Blink app, the last step can open the app instead.
      </p>
      <ol className="steps">
        <li>
          <button type="button" className="btn" onClick={begin} disabled={busy !== null}>
            {busy === 'start' ? 'Starting…' : 'Start sign-in'}
          </button>
          {start?.kind === 'unavailable' && (
            <Notice kind="info">
              {start.reason === 'blink_not_configured' ? 'Sign-in is not possible yet: this hub has no Blink client installed.' : start.detail}
            </Notice>
          )}
          {start?.kind === 'started' &&
            (url ? (
              <p>
                <a href={url} target="_blank" rel="noreferrer noopener" className="btn btn-primary">
                  Open Blink's sign-in page
                </a>{' '}
                <span className="muted small">Open for 15 minutes.</span>
              </p>
            ) : (
              <details>
                <summary>The hub's answer</summary>
                <pre className="json">{JSON.stringify(start.data, null, 2)}</pre>
              </details>
            ))}
        </li>
        <li>
          <label className="field">
            <span>
              After signing in, Blink's page moves to an address starting with <code>{CALLBACK}</code>. It usually shows an error or “not
              supported”; that is expected. Copy that whole address from the address bar and paste it here.
            </span>
            <input
              type="url"
              inputMode="url"
              autoComplete="off"
              spellCheck={false}
              maxLength={4000}
              value={callbackUrl}
              onChange={(e) => setCallbackUrl(e.target.value)}
              placeholder="Address after sign-in"
            />
          </label>
          <button type="button" className="btn" onClick={finish} disabled={busy !== null || callbackUrl.trim() === ''}>
            {busy === 'complete' ? 'Finishing…' : 'Finish sign-in'}
          </button>
        </li>
      </ol>
      {result && <Notice kind={result.kind}>{result.text}</Notice>}
    </div>
  );
}

export function BlinkPanel({ blink, onChanged }: { blink: BlinkDescription; onChanged: () => void }) {
  const { isAdmin, timeZone } = useSession();
  const confirm = useConfirm();
  const [note, setNote] = useState<string | null>(null);
  const caps = Object.entries(blink.caps ?? {});
  const cams = blink.cameras ?? [];
  const modules = blink.sync_modules ?? [];
  const readAt = blink.status_read_at ? Date.parse(blink.status_read_at) / 1000 : null;

  const signOut = () =>
    confirm.ask(
      'Sign out of Blink?',
      'The hub forgets its Blink session. Camera status and snapshots stop until someone signs in again. Clips keep arriving from the display.',
      'Sign out',
      async () => {
        try {
          await api.blinkLogout();
          onChanged();
        } catch (err) {
          setNote(describeError(err));
        }
      },
    );

  return (
    <section className="card" id="blink" aria-labelledby="blink-title">
      <div className="card-head">
        <h2 id="blink-title">Blink</h2>
        <Badge tone={tone(blink.state)}>{blinkStateText(blink.state)}</Badge>
      </div>
      <p>{blinkExplain(blink)}</p>
      {blink.detail && blink.state !== 'ok' && <p className="muted small">Last word from the hub: {blink.detail}</p>}
      {caps.length > 0 && (
        <p className="muted small">
          {caps.map(([k, v]) => `${CAP_NAMES[k] ?? k}: ${v ? 'yes' : 'no'}`).join(' · ')}
        </p>
      )}
      {cams.length > 0 && (
        <ul className="plain blink-cams" data-testid="blink-cameras">
          {cams.map((c) => (
            <li key={`${c.kind}-${c.name}`}>
              <strong>{c.name}</strong> <span className="muted">{c.kind}</span> <Badge tone={c.online ? 'ok' : 'bad'}>{c.online ? 'online' : 'offline'}</Badge>{' '}
              {c.battery && <Badge tone={c.battery === 'low' ? 'warn' : 'neutral'}>battery {c.battery}</Badge>}
            </li>
          ))}
        </ul>
      )}
      {modules.map((m) => (
        <p className="muted small" key={m.name}>
          Sync Module {m.name}: {m.online === false ? 'offline' : 'online'}, local storage {m.local_storage ?? 'unknown'}
        </p>
      ))}
      {readAt && <p className="muted small">Read from Blink {formatTs(readAt, timeZone)}.</p>}
      {isAdmin && blink.state === 'ok' && (
        <div className="actions">
          <button
            type="button"
            className="btn btn-small"
            onClick={() => {
              void api.blinkRefresh().then(() => setNote('Reading Blink now; the page updates when it is done.'), (err: unknown) => setNote(describeError(err)));
            }}
          >
            Read Blink now
          </button>
          <button type="button" className="btn btn-small btn-danger" onClick={signOut}>
            Sign out of Blink
          </button>
        </div>
      )}
      {note && <Notice kind="info" onClose={() => setNote(null)}>{note}</Notice>}
      {isAdmin && blink.verification && <PinStep blink={blink} onChanged={onChanged} />}
      {isAdmin &&
        (blink.state === 'ok' ? (
          <details className="signin-again">
            <summary>Sign in again (another account, or a fresh session)</summary>
            <SignIn onChanged={onChanged} />
          </details>
        ) : (
          <SignIn onChanged={onChanged} />
        ))}
      {confirm.dialog}
    </section>
  );
}
