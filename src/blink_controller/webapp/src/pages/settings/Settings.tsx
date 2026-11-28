import { NavLink, Outlet } from 'react-router';
import { Notice } from '../../components/ui';
import { useSession } from '../../state/session';

const TABS = [
  { to: '/settings', label: 'Cameras', end: true },
  { to: '/settings/alerts', label: 'Alerts' },
  { to: '/settings/displays', label: 'Displays' },
  { to: '/settings/people', label: 'People' },
  { to: '/settings/config', label: 'All settings' },
  { to: '/settings/secrets', label: 'Secrets' },
  { to: '/settings/history', label: 'History' },
];

export function Settings() {
  const { isAdmin, me } = useSession();
  if (!isAdmin) {
    return (
      <section>
        <h1>Settings</h1>
        <Notice kind="info">
          Settings are for admins. You can watch cameras, browse events and mark them reviewed
          {me.role === 'family' ? '; as family you can also snooze alerts (bell menu), pin clips, ask for a snapshot, export and talk.' : '.'}
        </Notice>
      </section>
    );
  }
  return (
    <section>
      <div className="page-head">
        <h1>Settings</h1>
      </div>
      <nav className="subnav" aria-label="Settings">
        {TABS.map((t) => (
          <NavLink key={t.to} to={t.to} end={t.end} className={({ isActive }) => `subnav-link${isActive ? ' active' : ''}`}>
            {t.label}
          </NavLink>
        ))}
      </nav>
      <Outlet />
    </section>
  );
}
