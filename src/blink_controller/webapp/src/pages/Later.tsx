import { Link } from 'react-router';

const TEXT: Record<string, { title: string; body: string }> = {
  live: {
    title: 'Live view',
    body: 'Live video with sound starts from the Cameras page: tap a camera’s picture. It needs the hub’s Blink sign-in, and it wakes the camera, so it stops when you close it. A doorbell press can open it by itself: tick “Open live view when the doorbell is pressed” in the bell menu at the top (this browser only; it closes after a minute unless you use it).',
  },
  zones: {
    title: 'Zones',
    body: 'Drawing zones on a camera picture comes in a later version. Until then the raw settings are under Settings, All settings. Alert rules and targets are under Settings, Alerts.',
  },
};

export function Later({ what }: { what: 'live' | 'zones' }) {
  const t = TEXT[what]!;
  return (
    <section>
      <h1>{t.title}</h1>
      <p className="lead">{t.body}</p>
      <p>
        <Link to="/">Back to the cameras</Link>
      </p>
    </section>
  );
}

export function NotFound() {
  return (
    <section>
      <h1>Page not found</h1>
      <p>
        There is nothing at this address. <Link to="/">Go to the cameras</Link>.
      </p>
    </section>
  );
}
