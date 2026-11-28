import { formatTs } from '../lib/time';
import { offlineStatus } from '../lib/offline/status';
import { useAlerts } from '../state/alerts';
import { useLiveStatus } from '../state/live';
import { useOffline } from '../state/offline';
import { useAppState } from '../state/push';
import { applyUpdate } from '../sw/register';

/**
 * One strip under the header for the connection to the hub: offline (and the time of what is shown), a sign-in
 * that ran out (never shown as offline), actions waiting to be sent, actions the hub refused, a new version.
 */
export function OfflineBanner({ timeZone }: { timeZone: string }) {
  const status = useOffline();
  const app = useAppState();
  const { signedOut } = useAlerts();
  const socket = useLiveStatus();
  // The alerts' own notice (Toasts.tsx) may already say it; an open live socket proves the sign-in is good again.
  const signIn = status.signIn && !signedOut && socket !== 'open';
  return (
    <div className="conn-strip" data-testid="conn-strip">
      {signIn && (
        <div className="conn conn-signin" role="alert" data-testid="signin-banner">
          <span>Your sign-in has run out. Nothing new arrives until you sign in again.</span>
          <button type="button" className="btn btn-small btn-primary" onClick={() => window.location.reload()}>
            Sign in again
          </button>
        </div>
      )}
      {!signIn && !signedOut && status.offline && (
        <div className="conn conn-offline" role="status" data-testid="offline-banner">
          <span>
            <strong>Offline.</strong>{' '}
            {status.asOf !== null
              ? `The hub cannot be reached. Showing what this device received, as of ${formatTs(status.asOf / 1000, timeZone)}.`
              : 'The hub cannot be reached.'}
          </span>
        </div>
      )}
      {status.waiting > 0 && (
        <div className="conn conn-waiting" role="status" data-testid="outbox-waiting">
          <span>
            Waiting to send ({status.waiting}): {status.waiting === 1 ? 'one change is' : `${status.waiting} changes are`} sent when the hub can be
            reached.
          </span>
        </div>
      )}
      {status.notices.map((n) => (
        <div key={n.id} className="conn conn-refused" role="alert" data-testid="outbox-notice">
          <span>{n.text}</span>
          <button type="button" className="btn-plain conn-close" aria-label="Dismiss" onClick={() => offlineStatus.dismiss(n.id)}>
            ×
          </button>
        </div>
      ))}
      {app.updateReady && (
        <div className="conn conn-update" role="status" data-testid="update-ready">
          <span>A new version of the app is ready.</span>
          <button type="button" className="btn btn-small" onClick={applyUpdate} data-testid="update-reload">
            Reload
          </button>
        </div>
      )}
    </div>
  );
}
