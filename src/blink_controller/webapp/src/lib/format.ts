export function bytes(n: number | null | undefined): string {
  if (n === null || n === undefined || !Number.isFinite(n)) return '';
  const units = ['B', 'KB', 'MB', 'GB', 'TB'];
  let value = n;
  let unit = 0;
  while (value >= 1024 && unit < units.length - 1) {
    value /= 1024;
    unit++;
  }
  const digits = unit === 0 || value >= 100 ? 0 : value >= 10 ? 1 : 2;
  return `${value.toFixed(digits)} ${units[unit]}`;
}

export function percent(part: number | null | undefined, whole: number | null | undefined): number | null {
  if (part === null || part === undefined || !whole) return null;
  return Math.max(0, Math.min(100, (part / whole) * 100));
}

/** Plain words for the display's drive state as the hub reports it (technical approach 3.6). */
export function usbStateText(state: string | null | undefined): string {
  switch (state) {
    case 'sd_init':
      return 'Starting the card';
    case 'sd_error':
      return 'Card error';
    case 'wait_host':
      return 'Waiting for the Sync Module';
    case 'host_idle':
      return 'Sync Module connected, idle';
    case 'host_writing':
      return 'Sync Module is recording';
    case 'scanning':
      return 'Looking for new clips';
    case 'uploading':
      return 'Uploading clips';
    case 'cleanup':
      return 'Cleaning up the card';
    case 'fs_unsupported':
      return 'Card format not supported';
    case null:
    case undefined:
    case '':
      return 'Not reported yet';
    default:
      return state;
  }
}

export function blinkStateText(state: string | null | undefined): string {
  switch (state) {
    case 'ok':
      return 'Signed in';
    case 'needs_login':
      return 'Sign-in needed';
    case 'unreachable':
      return 'Cannot reach Blink';
    case 'not_configured':
      return 'Not set up';
    default:
      return 'Unknown';
  }
}

export function kindText(kind: string): string {
  switch (kind) {
    case 'motion':
      return 'Motion';
    case 'doorbell':
      return 'Doorbell';
    case 'system':
      return 'System';
    default:
      return kind;
  }
}
