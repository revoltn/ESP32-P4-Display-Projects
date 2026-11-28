import { NavLink } from 'react-router';
import { usePush } from '../state/push';

/** The bell menu's part about the phone app: notifications on this device, and installing the app. */
export function AppMenuItems() {
  const push = usePush();
  const state =
    push.state === 'on' ? 'on' : push.state === 'blocked' ? 'blocked by the browser' : push.state === 'off' ? 'off' : 'not available here';
  return (
    <div className="menu-app" data-testid="menu-app">
      <h2>Phone and notifications</h2>
      <p>
        <NavLink to="/notifications" data-testid="menu-notifications">
          Notifications on this device: {state}
        </NavLink>
      </p>
      {push.app.standalone ? null : push.app.canInstall ? (
        <p>
          <button type="button" className="btn btn-small" onClick={() => void push.install()} data-testid="menu-install">
            Install app
          </button>
        </p>
      ) : (
        <p className="muted small">
          To install: in Chrome’s menu (three dots), tap “Add to home screen” or “Install app”.
        </p>
      )}
    </div>
  );
}
