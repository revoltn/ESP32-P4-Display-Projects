// The health watch as the page shows it (hub health.py, GET /health): pure helpers for the header's shield and the
// Health card on the System page. Nothing here touches React, the network or the clock.

import type { HealthCheck, HealthLevel, HealthMessage, HealthResponse } from '../api/types';

/** The shield's colour: neutral until the first answer, then the hub's worst level. */
export type ShieldLevel = 'ok' | 'warn' | 'bad' | 'unknown';

export function shieldLevel(h: HealthResponse | null | undefined): ShieldLevel {
  return h ? h.level : 'unknown';
}

export function levelText(level: HealthLevel | ShieldLevel): string {
  switch (level) {
    case 'ok':
      return 'OK';
    case 'warn':
      return 'Needs attention';
    case 'bad':
      return 'Problem';
    case 'off':
      return 'Off';
    default:
      return 'Unknown';
  }
}

const RANK: Record<string, number> = { bad: 0, warn: 1 };

/** The checks that are amber or red, red first, in the hub's order otherwise. */
export function problems(h: HealthResponse | null | undefined): HealthCheck[] {
  if (!h) return [];
  return h.checks
    .map((c, i) => ({ c, i }))
    .filter(({ c }) => c.level === 'warn' || c.level === 'bad')
    .sort((a, b) => (RANK[a.c.level] ?? 2) - (RANK[b.c.level] ?? 2) || a.i - b.i)
    .map(({ c }) => c);
}

/** The shield's tooltip and label: one line. */
export function shieldTitle(h: HealthResponse | null | undefined): string {
  if (!h) return 'Health: not known yet';
  const bad = problems(h);
  if (bad.length === 0) return 'Health: everything is working';
  const names = bad.map((c) => c.title).join(', ');
  return `Health: ${bad.length === 1 ? '1 problem' : `${bad.length} problems`} - ${names}`;
}

/** A quiet toast for a `health` message: the headline and the sentence. */
export function healthToastText(msg: Pick<HealthMessage, 'level' | 'text' | 'check'>, title: string): { headline: string; detail: string } {
  return {
    headline: msg.level === 'ok' ? `${title}: recovered` : `${title}: ${levelText(msg.level).toLowerCase()}`,
    detail: msg.text,
  };
}

/** The checks' titles as the hub names them, for a message that carries only the id. */
export const CHECK_TITLES: Record<string, string> = {
  display_offline: 'Display offline',
  drive_removed: 'Drive removed',
  no_clips: 'No clips',
  blink_signin: 'Blink sign-in',
  push: 'Blink push',
  battery: 'Camera batteries',
  share_space: 'Share space',
  card_space: 'Card space',
  detector: 'Object detector',
  wifi: 'Display Wi-Fi',
};

export function checkTitle(id: string): string {
  return CHECK_TITLES[id] ?? id.replace(/_/g, ' ');
}
