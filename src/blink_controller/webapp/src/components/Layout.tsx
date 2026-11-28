import type { ReactNode } from 'react';
import { NavLink, Outlet } from 'react-router';
import { blinkStateText } from '../lib/format';
import type { Ability } from '../lib/roles';
import { useLiveStatus } from '../state/live';
import { useAlerts } from '../state/alerts';
import { useSession } from '../state/session';
import { HealthShield } from './HealthShield';
import { BottomNav } from './BottomNav';
import { LiveHost } from './LiveHost';
import { OfflineBanner } from './OfflineBanner';
import { AlertMenu, SignedOutNotice, SoundGate, Toasts } from './Toasts';

interface NavItem {
  to: string;
  label: string;
  admin?: boolean;
  later?: string;
}

export const NAV: NavItem[] = [
  { to: '/', label: 'Cameras' },
  { to: '/events', label: 'Events' },
  { to: '/timeline', label: 'Timeline' },
  { to: '/system', label: 'System' },
  { to: '/settings', label: 'Settings', admin: true },
  { to: '/zones', label: 'Zones', later: 'N1c' },
];

function LiveIndicator() {
  const status = useLiveStatus();
  const open = status === 'open';
  const text = open ? 'Live' : status === 'connecting' ? 'Connecting' : 'Reconnecting';
  return (
    <span
      className={`live-dot ${open ? 'live-on' : 'live-off'}`}
      title={open ? 'Live updates are on' : 'Live updates are off; reconnecting. Pages still work.'}
      data-testid="live-status"
      data-status={status}
    >
      <span className="dot" aria-hidden="true" />
      {text}
    </span>
  );
}

export function Layout() {
  const { me, isAdmin } = useSession();
  const { unread } = useAlerts();
  const items = NAV.filter((item) => !item.admin || isAdmin);
  const who = me.name || me.user;
  return (
    <div className="app">
      <header className="topbar">
        <div className="brand">
          <span className="brand-mark" aria-hidden="true">
            ◉
          </span>
          <span className="brand-name">Blink hub</span>
        </div>
        <nav className="nav" aria-label="Main">
          {items.map((item) => (
            <NavLink
              key={item.to}
              to={item.to}
              end={item.to === '/'}
              className={({ isActive }) => `nav-link${isActive ? ' active' : ''}${item.later ? ' later' : ''}`}
            >
              {item.label}
              {item.to === '/events' && unread > 0 && (
                <span className="nav-badge" data-testid="unread-badge" aria-label={`${unread} unread alert${unread === 1 ? '' : 's'}`}>
                  {unread > 99 ? '99+' : unread}
                </span>
              )}
              {item.later && <span className="soon">later</span>}
            </NavLink>
          ))}
        </nav>
        <div className="topbar-right">
          <LiveIndicator />
          <SoundGate />
          <AlertMenu />
          {/* Right of the sound button: that one goes away at the first click, which must not move the shield. */}
          <HealthShield />
          {me.blink !== 'ok' && (
            <NavLink to="/system#blink" className="chip chip-warn" title="Blink connection">
              Blink: {blinkStateText(me.blink)}
            </NavLink>
          )}
          <span className="user" data-testid="user">
            <span className="user-name" title={me.email ?? me.user}>
              {who}
            </span>
            <span className={`role role-${me.role}`} data-testid="role">
              {me.break_glass ? 'admin (local)' : me.role}
            </span>
          </span>
        </div>
        {/* Inside the sticky header, so "offline" and "waiting to send" stay in view while scrolling. */}
        <OfflineBanner timeZone={me.timezone} />
      </header>
      <main className="main">
        <SignedOutNotice />
        <Outlet />
      </main>
      <LiveHost />
      <Toasts />
      <footer className="footer muted">
        Times are {me.timezone} · hub {me.hub_version}
      </footer>
      <BottomNav unread={unread} isAdmin={isAdmin} />
    </div>
  );
}

/** Shown only to a role that may do `what` (lib/roles.ts). */
export function Can({ what, children }: { what: Ability; children: ReactNode }) {
  const { can } = useSession();
  return can(what) ? <>{children}</> : null;
}

export function AdminOnly({ children }: { children: ReactNode }) {
  const { isAdmin } = useSession();
  return isAdmin ? <>{children}</> : null;
}
