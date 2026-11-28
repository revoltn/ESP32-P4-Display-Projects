// Live view opened by a doorbell press, pure parts: when a doorbell message may open live view by itself,
// how long such a view runs, and what it says. state/alerts.tsx and components/LiveView.tsx wire it up.
//
// The hub never starts a live view on a press; this browser asks for one (POST /live, as a tap on a tile
// does) only when the person turned the setting on, the page is in view and nothing else is live.

/** This browser's switch (localStorage, default off). */
export const AUTO_LIVE_KEY = 'blinkhub.alerts.autolive';

/** system.live.doorbell_s when the hub does not send it (a hub older than 2026-11-28). */
export const DOORBELL_LIVE_DEFAULT_S = 60;
export const DOORBELL_LIVE_MIN_S = 15;
export const DOORBELL_LIVE_MAX_S = 300;

/** A doorbell message older than this (press time to now) never opens live view by itself. */
export const DOORBELL_STALE_S = 30;

/** The limit as the hub sends it on /me (`live_doorbell_s`); anything missing or odd is the default. */
export function doorbellLimitS(raw: unknown): number {
  if (typeof raw !== 'number' || !Number.isFinite(raw)) return DOORBELL_LIVE_DEFAULT_S;
  return Math.min(DOORBELL_LIVE_MAX_S, Math.max(DOORBELL_LIVE_MIN_S, Math.round(raw)));
}

export interface AutoOpenInput {
  /** The browser's switch. */
  on: boolean;
  /** document.visibilityState === 'visible'. */
  visible: boolean;
  /** A live view is already on the page (any camera). */
  liveOpen: boolean;
  /** The same press again: a repeat message, or another press at this camera inside the dedupe window. */
  repeat: boolean;
  /** The press time, epoch seconds (the message's ts). */
  tsS: number;
  nowMs: number;
}

/** Why a doorbell message did not open live view; null = open it. */
export type AutoOpenSkip = 'off' | 'hidden' | 'open' | 'repeat' | 'stale';

export function autoOpenSkip(i: AutoOpenInput): AutoOpenSkip | null {
  if (!i.on) return 'off';
  if (!i.visible) return 'hidden';
  if (i.liveOpen) return 'open';
  if (i.repeat) return 'repeat';
  if (!Number.isFinite(i.tsS) || i.nowMs / 1000 - i.tsS > DOORBELL_STALE_S) return 'stale';
  return null;
}

/**
 * The auto-close clock of a doorbell-opened view. It starts when the picture starts (or when the view
 * ends without one: a refusal stays readable for the same time, then goes), so a camera that takes 20 s
 * to wake still gives the full limit of picture. Any use of the view stops it for good.
 */
export type AutoClose =
  | { kind: 'waiting' }
  | { kind: 'counting'; from: number }
  | { kind: 'staying' };

/** Seconds left on a counting clock (whole seconds, never below 0); null when it is not counting. */
export function autoCloseLeftS(state: AutoClose, limitS: number, nowMs: number): number | null {
  if (state.kind !== 'counting') return null;
  return Math.max(0, Math.ceil(limitS - (nowMs - state.from) / 1000));
}

/** The line the view shows while it was opened by the doorbell. */
export function autoCloseText(state: AutoClose, limitS: number, nowMs: number): string {
  switch (state.kind) {
    case 'waiting':
      return `Opened by the doorbell - closes ${limitS} s after the picture starts`;
    case 'counting':
      return `Opened by the doorbell - closes in ${autoCloseLeftS(state, limitS, nowMs)} s`;
    case 'staying':
      return 'Staying open';
  }
}
