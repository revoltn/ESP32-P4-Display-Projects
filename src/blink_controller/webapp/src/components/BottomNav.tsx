import { useEffect, useRef, useSyncExternalStore, type ReactNode } from 'react';
import { NavLink, useLocation } from 'react-router';

// The phone's navigation: a bar at the bottom, in reach of the thumb, with the three pages the family uses most
// (Home = Cameras, Timeline, Events), the notification settings, and "More" for the rest. Shown only on narrow
// screens (styles.css), where the top navigation is hidden; it sits above the phone's gesture area (safe-area inset).

function Icon({ children }: { children: ReactNode }) {
  return (
    <svg className="bnav-icon" viewBox="0 0 24 24" width="24" height="24" aria-hidden="true" focusable="false" fill="none" stroke="currentColor" strokeWidth="2" strokeLinecap="round" strokeLinejoin="round">
      {children}
    </svg>
  );
}

const ICONS = {
  cameras: (
    <Icon>
      <rect x="3" y="6" width="13" height="12" rx="2" />
      <path d="M16 10l5-3v10l-5-3z" />
    </Icon>
  ),
  timeline: (
    <Icon>
      <path d="M3 7h10M3 12h16M3 17h7" />
    </Icon>
  ),
  events: (
    <Icon>
      <path d="M4 5h16M4 12h16M4 19h16" />
      <circle cx="4" cy="5" r="0.5" />
    </Icon>
  ),
  bell: (
    <Icon>
      <path d="M6 16V11a6 6 0 1 1 12 0v5l2 2H4z" />
      <path d="M10 20a2 2 0 0 0 4 0" />
    </Icon>
  ),
  more: (
    <Icon>
      <circle cx="5" cy="12" r="1.2" />
      <circle cx="12" cy="12" r="1.2" />
      <circle cx="19" cy="12" r="1.2" />
    </Icon>
  ),
};

function Tab({ to, label, icon, end, badge }: { to: string; label: string; icon: ReactNode; end?: boolean; badge?: number }) {
  return (
    <NavLink to={to} end={end} className={({ isActive }) => `bnav-item${isActive ? ' active' : ''}`}>
      <span className="bnav-icon-wrap">
        {icon}
        {badge ? <span className="bnav-badge" aria-label={`${badge} unread`}>{badge > 99 ? '99+' : badge}</span> : null}
      </span>
      <span className="bnav-label">{label}</span>
    </NavLink>
  );
}

export const PHONE_QUERY = '(max-width: 640px)';

function phoneNow(): boolean {
  try {
    return typeof window !== 'undefined' && window.matchMedia?.(PHONE_QUERY).matches === true;
  } catch {
    return false;
  }
}

function subscribePhone(fn: () => void): () => void {
  try {
    const mq = window.matchMedia?.(PHONE_QUERY);
    mq?.addEventListener?.('change', fn);
    return () => mq?.removeEventListener?.('change', fn);
  } catch {
    return () => undefined;
  }
}

/** True on a phone-width screen. Only then is the bottom bar in the page (one navigation for screen readers, not two). */
export function usePhoneWidth(): boolean {
  return useSyncExternalStore(subscribePhone, phoneNow, () => false);
}

export function BottomNav({ unread, isAdmin }: { unread: number; isAdmin: boolean }) {
  const phone = usePhoneWidth();
  return phone ? <Bar unread={unread} isAdmin={isAdmin} /> : null;
}

function Bar({ unread, isAdmin }: { unread: number; isAdmin: boolean }) {
  const more = useRef<HTMLDetailsElement>(null);
  const location = useLocation();
  // Close "More" after going somewhere.
  useEffect(() => {
    if (more.current) more.current.open = false;
  }, [location.pathname]);
  const inMore = ['/system', '/settings', '/zones'].some((p) => location.pathname.startsWith(p));
  return (
    <nav className="bnav" aria-label="Main (phone)" data-testid="bottom-nav">
      <Tab to="/" end label="Cameras" icon={ICONS.cameras} />
      <Tab to="/timeline" label="Timeline" icon={ICONS.timeline} />
      <Tab to="/events" label="Events" icon={ICONS.events} badge={unread} />
      <Tab to="/notifications" label="Alerts" icon={ICONS.bell} />
      <details className={`bnav-more${inMore ? ' active' : ''}`} ref={more}>
        <summary className="bnav-item">
          <span className="bnav-icon-wrap">{ICONS.more}</span>
          <span className="bnav-label">More</span>
        </summary>
        <div className="bnav-sheet" role="menu">
          <NavLink to="/system" role="menuitem">System</NavLink>
          {isAdmin && <NavLink to="/settings" role="menuitem">Settings</NavLink>}
          <NavLink to="/zones" role="menuitem">Zones (later)</NavLink>
        </div>
      </details>
    </nav>
  );
}
