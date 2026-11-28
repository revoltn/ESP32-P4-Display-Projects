import { useEffect, useRef, useState } from 'react';
import { Link, NavLink } from 'react-router';
import { api, describeError } from '../api/endpoints';
import { capitalize, toastHeadline, toastLifetimeMs, type Toast } from '../lib/alerts';
import { doorbellLimitS } from '../lib/doorbellLive';
import { ago, formatTs } from '../lib/time';
import { useCameras } from '../state/cameras';
import { useAlerts } from '../state/alerts';
import { useSession } from '../state/session';
import { AppMenuItems } from './AppMenuItems';
import { BellIcon } from './BellIcon';
import { ShieldIcon } from './HealthShield';
import { Notice } from './ui';

function ToastCard({ toast, cameraName, onDismiss, onWatch }: { toast: Toast; cameraName: string; onDismiss: () => void; onWatch: () => void }) {
  const [paused, setPaused] = useState(false);
  const [broken, setBroken] = useState(false);
  const dismiss = useRef(onDismiss);
  dismiss.current = onDismiss;
  // The timer starts again from the full time each time the pointer or focus leaves.
  useEffect(() => {
    if (paused) return;
    const timer = window.setTimeout(() => dismiss.current(), toastLifetimeMs(toast));
    return () => window.clearTimeout(timer);
  }, [paused, toast]);

  const health = toast.kind === 'health';
  const headline = health ? (toast.title ?? 'Health') : toastHeadline(toast, cameraName);
  const detail = health
    ? (toast.text ?? '')
    : [cameraName, toast.label ? capitalize(toast.label) : null, ago(toast.ts)].filter(Boolean).join(' · ');
  const body = (
    <>
      <span className="toast-pic">
        {health ? (
          <span className={`toast-icon health-shield health-${toast.level ?? 'unknown'}`}>
            <ShieldIcon />
          </span>
        ) : toast.still && !broken ? (
          <img
            src={api.stillUrl(toast.still, { w: 160, h: 90, fit: 'cover', fmt: 'webp' })}
            alt=""
            width={96}
            height={54}
            decoding="async"
            onError={() => setBroken(true)}
          />
        ) : (
          <span className="toast-icon">
            <BellIcon />
          </span>
        )}
      </span>
      <span className="toast-text">
        <strong className="toast-title">{headline}</strong>
        <span className="toast-detail muted">{detail}</span>
      </span>
    </>
  );
  return (
    <li
      className={`toast${toast.kind === 'doorbell' ? ' toast-doorbell' : ''}${health ? ' toast-health' : ''}`}
      data-testid="toast"
      data-kind={toast.kind}
      onMouseEnter={() => setPaused(true)}
      onMouseLeave={() => setPaused(false)}
      onFocus={() => setPaused(true)}
      onBlur={() => setPaused(false)}
    >
      {health ? (
        <Link to="/system#health" className="toast-link" onClick={onDismiss}>
          {body}
        </Link>
      ) : toast.event ? (
        <Link to={`/events/${encodeURIComponent(toast.event)}`} className="toast-link" onClick={onDismiss}>
          {body}
        </Link>
      ) : (
        <div className="toast-link">{body}</div>
      )}
      {toast.kind === 'doorbell' && (
        // The toast stays: if the hub refuses (rest time, opens per hour), the live view says why and this is still here.
        <div className="toast-actions">
          <button type="button" className="btn btn-small btn-primary" onClick={onWatch} aria-label={`Watch live: ${cameraName}`} data-testid="toast-watch">
            Watch live
          </button>
        </div>
      )}
      <button type="button" className="btn-plain toast-close" onClick={onDismiss} aria-label={`Dismiss: ${headline}`}>
        ×
      </button>
    </li>
  );
}

function ToastList() {
  const { toasts, dismissToast, live } = useAlerts();
  const { nameOf } = useCameras();
  return (
    <>
      {toasts.map((t) => (
        <ToastCard key={t.id} toast={t} cameraName={nameOf(t.camera)} onDismiss={() => dismissToast(t.id)} onWatch={() => live.open(t.camera)} />
      ))}
    </>
  );
}

/**
 * New alerts, stacked, newest on top. The region exists before the first alert so a screen reader
 * announces what is added to it.
 */
export function Toasts() {
  const { toasts } = useAlerts();
  return (
    <div className="toasts" role="region" aria-label="New alerts" aria-live="polite">
      {toasts.length > 0 && (
        <ul className="toast-list">
          <ToastList />
        </ul>
      )}
    </div>
  );
}

/** Shown until the page may make sound (the first click, key press or tap anywhere also does it). */
export function SoundGate() {
  const { sound } = useAlerts();
  if (!sound.on || sound.unlocked) return null;
  return (
    <button
      type="button"
      className="btn btn-small sound-gate"
      onClick={() => void sound.enable()}
      title="Browsers keep a page silent until you use it once. Click to let alerts make a sound."
      data-testid="enable-sound"
    >
      Enable sound
    </button>
  );
}

/** This browser's alert settings: sound, desktop notifications, live view on a doorbell press. Everyone may change them. */
export function AlertMenu() {
  const { sound, desktop, unread, autoLive } = useAlerts();
  const { isAdmin, me, can } = useSession();
  const supported = desktop.permission !== 'unsupported';
  return (
    <details className="alert-menu">
      <summary aria-label={`Alert settings for this browser${unread ? `, ${unread} unread` : ''}`}>
        <BellIcon size={16} />
      </summary>
      <div className="alert-menu-panel">
        <h2>Alerts in this browser</h2>
        <label className="check">
          <input type="checkbox" checked={sound.on} onChange={(e) => sound.setOn(e.target.checked)} /> Play a sound for new alerts
        </label>
        <p>
          <button type="button" className="btn btn-small" onClick={sound.test}>
            Play a test sound
          </button>
        </p>
        <label className="check">
          <input
            type="checkbox"
            checked={desktop.on}
            disabled={!supported || desktop.permission === 'denied'}
            onChange={(e) => void desktop.setOn(e.target.checked)}
          />{' '}
          Desktop notifications
        </label>
        <p className="muted small">
          {!supported
            ? 'This browser cannot show desktop notifications.'
            : desktop.permission === 'denied'
              ? 'Notifications are blocked for this site in the browser settings.'
              : 'Shown only while this page is open in a tab, and only when you are looking elsewhere. The browser asks once when you turn this on.'}
        </p>
        <label className="check">
          <input type="checkbox" checked={autoLive.on} onChange={(e) => autoLive.setOn(e.target.checked)} data-testid="auto-live" /> Open live view
          when the doorbell is pressed
        </label>
        <p className="muted small">
          Only while this page is showing and nothing else is live. It closes by itself {doorbellLimitS(me.live_doorbell_s)} s after the
          picture starts, unless you click or tap it, and goes back to the page you were on. Each live view wakes the camera and uses
          its battery.
        </p>
        {can('snooze') && <SnoozeAll />}
        <AppMenuItems />
        {isAdmin && (
          <p>
            <NavLink to="/settings/alerts">Alert rules and targets</NavLink>
          </p>
        )}
      </div>
    </details>
  );
}

/** Hold back every alert for a while (family and admin; per camera and per rule: Settings, Alerts). */
function SnoozeAll() {
  const alerts = useAlerts();
  const { timeZone } = useSession();
  const [error, setError] = useState<string | null>(null);
  const all = alerts.state?.snoozes.find((s) => s.scope === 'all');
  const run = async (fn: () => Promise<unknown>) => {
    setError(null);
    try {
      await fn();
    } catch (err) {
      setError(describeError(err));
    }
    alerts.refresh();
  };
  return (
    <div className="snooze-all" data-testid="snooze-all">
      <h2>Snooze</h2>
      {all ? (
        <p className="small">
          All alerts are held back until {formatTs(all.until, timeZone)}, by {all.by_name ?? all.by}.{' '}
          <button type="button" className="btn-link" onClick={() => void run(() => api.unsnooze('all'))}>
            End now
          </button>
        </p>
      ) : (
        <p className="muted small">Hold back every alert for a while. They still appear on the events.</p>
      )}
      <p>
        <button type="button" className="btn btn-small" onClick={() => void run(() => api.snooze('all', 60))} aria-label="All alerts off for 1 hour">
          1 hour
        </button>{' '}
        <button type="button" className="btn btn-small" onClick={() => void run(() => api.snooze('all', 240))} aria-label="All alerts off for 4 hours">
          4 hours
        </button>
      </p>
      {error && <p className="small tone-warn" role="alert">{error}</p>}
    </div>
  );
}

/** The sign-in ran out: nothing more arrives until the person signs in again. */
export function SignedOutNotice() {
  const { signedOut } = useAlerts();
  if (!signedOut) return null;
  return (
    <Notice kind="error" title="Sign in again">
      Your sign-in has expired, so new alerts are not arriving.{' '}
      <button type="button" className="btn-link" onClick={() => window.location.reload()} data-testid="sign-in-again">
        Sign in again
      </button>
    </Notice>
  );
}
