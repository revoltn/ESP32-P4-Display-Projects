import { StrictMode } from 'react';
import { createRoot } from 'react-dom/client';
import { App } from './App';
import { listenForInstall, registerServiceWorker } from './sw/register';
import './styles.css';

// The installable, offline app (webapp/README.md, "Phone app and notifications"). The worker only in a built app:
// in development it would serve stale files from its cache.
listenForInstall();
if (import.meta.env.PROD) void registerServiceWorker();

const root = document.getElementById('root');
if (!root) throw new Error('no #root element');
createRoot(root).render(
  <StrictMode>
    <App />
  </StrictMode>,
);
