import { useEffect, useRef, useState } from 'react';
import { Link, NavLink } from 'react-router';
import { api } from '../api/endpoints';
import { capitalize, toastHeadline, toastLifetimeMs, type Toast } from '../lib/alerts';
import { ago } from '../lib/time';
import { useCameras } from '../state/cameras';
import { useAlerts } from '../state/alerts';
import { useSession } from '../state/session';
import { BellIcon } from './BellIcon';
import { Notice } from './ui';

function ToastCard({ toast, cameraName, onDismiss }: { toast: Toast; cameraName: string; onDismiss: () => void }) {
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

  const headline = toastHeadline(toast, cameraName);
  const detail = [cameraName, toast.label ? capitalize(toast.label) : null, ago(toast.ts)].filter(Boolean).join(' · ');
  const body = (
    <>
      <span className="toast-pic">
        {toast.still && !broken ? (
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
      className={`toast${toast.kind === 'doorbell' ? ' toast-doorbell' : ''}`}
      data-testid="toast"
      onMouseEnter={() => setPaused(true)}
      onMouseLeave={() => setPaused(false)}
      onFocus={() => setPaused(true)}
      onBlur={() => setPaused(false)}
    >
      {toast.event ? (
        <Link to={`/events/${encodeURIComponent(toast.event)}`} className="toast-link" onClick={onDismiss}>
          {body}
        </Link>
      ) : (
        <div className="toast-link">{body}</div>
      )}
      <button type="button" className="btn-plain toast-close" onClick={onDismiss} aria-label={`Dismiss: ${headline}`}>
        ×
      </button>
    </li>
  );
}

function ToastList() {
  const { toasts, dismissToast } = useAlerts();
  const { nameOf } = useCameras();
  return (
    <>
      {toasts.map((t) => (
        <ToastCard key={t.id} toast={t} cameraName={nameOf(t.camera)} onDismiss={() => dismissToast(t.id)} />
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
      className="btn btn-small"
      onClick={() => void sound.enable()}
      title="Browsers keep a page silent until you use it once. Click to let alerts make a sound."
      data-testid="enable-sound"
    >
      Enable sound
    </button>
  );
}

/** This browser's alert settings: sound and desktop notifications. Everyone may change them. */
export function AlertMenu() {
  const { sound, desktop, unread } = useAlerts();
  const { isAdmin } = useSession();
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
        {isAdmin && (
          <p>
            <NavLink to="/settings/alerts">Alert rules and targets</NavLink>
          </p>
        )}
      </div>
    </details>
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
