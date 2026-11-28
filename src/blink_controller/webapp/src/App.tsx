import { BrowserRouter, Route, Routes } from 'react-router';
import { describeError } from './api/endpoints';
import { Layout } from './components/Layout';
import { Notice } from './components/ui';
import { Dashboard } from './pages/Dashboard';
import { Events } from './pages/Events';
import { EventView } from './pages/EventView';
import { Later, NotFound } from './pages/Later';
import { Notifications } from './pages/Notifications';
import { OfflineSync } from './state/offline';
import { PushProvider, WorkerMessages } from './state/push';
import { CamerasSettings } from './pages/settings/Cameras';
import { ConfigEditor } from './pages/settings/ConfigEditor';
import { Displays } from './pages/settings/Displays';
import { History } from './pages/settings/History';
import { Alerts } from './pages/settings/Alerts';
import { People } from './pages/settings/People';
import { Secrets } from './pages/settings/Secrets';
import { Settings } from './pages/settings/Settings';
import { System } from './pages/System';
import { Timeline } from './pages/Timeline';
import { AlertsProvider } from './state/alerts';
import { LiveProvider } from './state/live';
import { isAuthProblem, SessionProvider, type SessionLoad } from './state/session';

export function SessionFallback({ load, retry }: { load: SessionLoad; retry: () => void }) {
  if (load.state === 'loading') {
    return (
      <div className="splash">
        <p className="muted">Loading…</p>
      </div>
    );
  }
  const err = load.state === 'error' ? load.error : null;
  return (
    <div className="splash">
      <h1>Blink hub</h1>
      {isAuthProblem(err) ? (
        <Notice kind="warn" title={err.status === 403 ? 'No access' : 'Not signed in'}>
          {describeError(err)}
        </Notice>
      ) : (
        <Notice kind="error" title="The hub did not answer.">
          {describeError(err)}{' '}
          <button type="button" className="btn-link" onClick={retry}>
            Try again
          </button>
        </Notice>
      )}
    </div>
  );
}

export function AppRoutes() {
  return (
    <Routes>
      <Route element={<Layout />}>
        <Route index element={<Dashboard />} />
        <Route path="events" element={<Events />} />
        <Route path="events/:id" element={<EventView />} />
        <Route path="timeline" element={<Timeline />} />
        <Route path="system" element={<System />} />
        <Route path="notifications" element={<Notifications />} />
        <Route path="settings" element={<Settings />}>
          <Route index element={<CamerasSettings />} />
          <Route path="config" element={<ConfigEditor />} />
          <Route path="alerts" element={<Alerts />} />
          <Route path="displays" element={<Displays />} />
          <Route path="people" element={<People />} />
          <Route path="secrets" element={<Secrets />} />
          <Route path="history" element={<History />} />
        </Route>
        <Route path="live" element={<Later what="live" />} />
        <Route path="zones" element={<Later what="zones" />} />
        <Route path="*" element={<NotFound />} />
      </Route>
    </Routes>
  );
}

export function App() {
  return (
    <BrowserRouter>
      <LiveProvider>
        <SessionProvider fallback={(load, retry) => <SessionFallback load={load} retry={retry} />}>
          <PushProvider>
            <OfflineSync />
            <WorkerMessages />
            <AlertsProvider>
              <AppRoutes />
            </AlertsProvider>
          </PushProvider>
        </SessionProvider>
      </LiveProvider>
    </BrowserRouter>
  );
}
