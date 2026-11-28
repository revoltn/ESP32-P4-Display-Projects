import { useCallback, useRef } from 'react';
import { useLocation, useNavigate } from 'react-router';
import { api } from '../api/endpoints';
import { doorbellLimitS } from '../lib/doorbellLive';
import { useAlerts, useHighlight, type LiveRequest } from '../state/alerts';
import { useCameras } from '../state/cameras';
import { useSession } from '../state/session';
import { LiveView } from './LiveView';

/**
 * The one live view of the page, over whatever page is open: from a tile, from a doorbell toast's
 * Watch live, or opened by a doorbell press when this browser asked for that. Nothing is fetched
 * while no view is open.
 */
export function LiveHost() {
  const { live } = useAlerts();
  if (!live.request) return null;
  return <HostedLiveView key={live.request.seq} request={live.request} onClose={live.close} />;
}

function where(loc: { pathname: string; search: string; hash: string }): string {
  return `${loc.pathname}${loc.search}${loc.hash}`;
}

function HostedLiveView({ request, onClose }: { request: LiveRequest; onClose: () => void }) {
  const { cameras, nameOf } = useCameras();
  const { me } = useSession();
  const { highlight } = useHighlight(request.camera);
  const location = useLocation();
  const navigate = useNavigate();
  // The page the person was on when the view opened; a doorbell-opened view that closes by itself goes back there.
  const returnTo = useRef(where(location));
  const here = useRef(returnTo.current);
  here.current = where(location);

  const timeUp = useCallback(() => {
    onClose();
    if (here.current !== returnTo.current) navigate(returnTo.current);
  }, [onClose, navigate]);

  const cam = cameras.find((c) => c.id === request.camera);
  const poster = cam?.still ? api.cameraStillUrl(cam.id, { w: 1280, h: 720, fit: 'cover', fmt: 'webp', v: cam.still_etag }) : undefined;
  return (
    <LiveView
      cameraId={request.camera}
      cameraName={cam?.name ?? nameOf(request.camera)}
      poster={poster}
      onClose={onClose}
      highlighted={!!highlight}
      highlightKind={highlight?.kind}
      {...(request.byDoorbell ? { autoClose: { limitS: doorbellLimitS(me.live_doorbell_s), onTimeUp: timeUp } } : {})}
    />
  );
}
