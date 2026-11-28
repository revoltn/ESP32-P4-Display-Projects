import type { ReactNode } from 'react';
import type { Device } from '../api/types';
import { bytes, usbStateText } from '../lib/format';
import { ago, duration, formatIso, isoToEpoch } from '../lib/time';
import { Badge, Dl } from './ui';

export function DeviceCard({ device, timeZone, children }: { device: Device; timeZone: string; children?: ReactNode }) {
  const h = device.health ?? {};
  const s = device.status ?? null;
  const seen = isoToEpoch(device.last_seen);
  const rssi = s?.wifi?.rssi;
  const uptime = s?.uptime;
  const card =
    h.sd_ok === false
      ? 'Error'
      : h.sd_ok === true
        ? `OK${typeof h.free_mb === 'number' ? `, ${bytes(h.free_mb * 1024 * 1024)} free` : ''}`
        : null;
  return (
    <article className="card device" data-testid={`device-${device.id}`}>
      <div className="card-head">
        <h3>
          {device.name} {device.name !== device.id && <span className="muted small">({device.id})</span>}
        </h3>
        <Badge tone={device.online ? 'ok' : 'bad'}>{device.online ? 'Online' : 'Offline'}</Badge>
        {h.low_space && <Badge tone="warn">Card nearly full</Badge>}
        {h.sd_ok === false && <Badge tone="bad">Card error</Badge>}
      </div>
      <Dl
        items={[
          ['Last contact', seen ? `${formatIso(device.last_seen, timeZone)} (${ago(seen)})` : 'Never'],
          [
            'Drive',
            <>
              {usbStateText(h.usb_state)} {h.usb_state && <code className="small muted">{h.usb_state}</code>}
            </>,
          ],
          ['Card', card],
          ['Clips waiting', typeof h.pending === 'number' ? String(h.pending) : null],
          ['Wi-Fi', typeof rssi === 'number' ? `${rssi} dBm` : null],
          ['Running for', typeof uptime === 'number' ? duration(uptime) : null],
          ['Firmware', device.firmware],
          ['Board', device.hardware],
          ['Last start', device.reset_reason],
          ['Address', device.ip],
          ['Heartbeat', device.status_at ? formatIso(device.status_at, timeZone) : null],
        ]}
      />
      {device.cmd_results.length > 0 && (
        <details>
          <summary>Recent command answers</summary>
          <ul className="plain">
            {device.cmd_results.map((r) => (
              <li key={`${r.id}-${r.at}`}>
                #{r.id}: {r.ok ? 'done' : 'failed'}
                {r.detail ? `, ${r.detail}` : ''}
              </li>
            ))}
          </ul>
        </details>
      )}
      {children}
    </article>
  );
}
