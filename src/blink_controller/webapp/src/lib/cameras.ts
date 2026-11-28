// Rules for the Cameras settings page. Pure functions, so they are easy to test.
//
// Two of them mirror the hub (hub/blink_hub/sm2.py): camera ids and how names are compared. A
// clip is filed under the camera whose Blink name matches the name in its file name, compared
// with letters and digits only, case folded ("Back Yard" in the Blink app is "BackYard" on the
// drive).

import type { CameraCfg } from '../api/types';

/** The three tile highlights of a camera, as the hub stores them (hub config_models.CameraHighlightsCfg). */
export type HighlightKey = 'doorbell' | 'motion' | 'clip';
export const HIGHLIGHT_KEYS: HighlightKey[] = ['doorbell', 'motion', 'clip'];
export const HL_MIN_S = 5;
export const HL_MAX_S = 300;

export const DEFAULT_HIGHLIGHTS: CameraCfg['highlights'] = {
  doorbell: { on: true, s: 30 },
  motion: { on: true, s: 30 },
  clip: { on: true, s: 30 },
};

/** What each highlight is called on the page, and what it looks like. */
export const HIGHLIGHT_LABELS: Record<HighlightKey, { title: string; help: string }> = {
  doorbell: { title: 'Doorbell press', help: 'Green border and a bell. Needs Blink push.' },
  motion: { title: 'Movement now', help: 'Quiet green border, a second or two after Blink sees it. Needs Blink push.' },
  clip: { title: 'New clip', help: 'Quiet light yellow border when a clip that just ended arrives from the Sync Module.' },
};

/** True for a whole number of seconds the hub accepts. */
export function validHighlightSeconds(s: number): boolean {
  return Number.isInteger(s) && s >= HL_MIN_S && s <= HL_MAX_S;
}

/** Talk loudness in dB (hub config_models: system.live.talk_gain_db, cameras[].talk_gain_db). */
export const TALK_GAIN_MAX_DB = 24;
export const DEFAULT_TALK_GAIN_DB = 12;

/** True for a camera's own talk loudness the hub accepts; null means "as all cameras". */
export function validTalkGain(db: number | null | undefined): boolean {
  return db === null || db === undefined || (Number.isInteger(db) && db >= 0 && db <= TALK_GAIN_MAX_DB);
}

/** Tiles on a display's summary screen (firmware BC_TILES_MAX). */
export const DISPLAY_TILES = 4;

const RESERVED = new Set(['con', 'prn', 'aux', 'nul', ...[1, 2, 3, 4, 5, 6, 7, 8, 9].flatMap((i) => [`com${i}`, `lpt${i}`])]);

/** sm2.match_key: letters and digits only, case folded. */
export function matchKey(name: string): string {
  return name.toLowerCase().replace(/[^a-z0-9]/g, '');
}

/** sm2.camera_id_for: a stable, share-safe id, lower case, a-z 0-9 _ - only. */
export function cameraIdFor(name: string): string {
  let id = name
    .trim()
    .toLowerCase()
    .replace(/[^a-z0-9_-]/g, '_')
    .replace(/^[_-]+|[_-]+$/g, '')
    .slice(0, 48);
  if (!id || RESERVED.has(id)) id = id ? `cam_${id}` : 'camera';
  return id;
}

/** An id not yet taken, the way the hub picks one (name, name_2, name_3, ...). */
export function freeId(wanted: string, taken: Set<string>): string {
  let id = wanted;
  for (let n = 2; taken.has(id); n++) id = `${wanted.slice(0, 44)}_${n}`;
  return id;
}

/**
 * The camera whose clips a Blink name would already be filed under, if any. The hub tries the
 * Blink names first, then ids and display names (config.camera_for_clip).
 */
export function clipOwner(cams: CameraCfg[], blinkName: string, exceptId?: string): CameraCfg | undefined {
  const key = matchKey(blinkName);
  if (!key) return undefined;
  const others = cams.filter((c) => c.id !== exceptId);
  return (
    others.find((c) => c.blink_name && matchKey(c.blink_name) === key) ??
    others.find((c) => c.id === cameraIdFor(blinkName) || matchKey(c.name) === key)
  );
}

/** What a display shows when its summary list is empty: visible cameras in order, one per tile. */
export function autoSelection(cams: CameraCfg[]): string[] {
  return cams.filter((c) => c.visible).slice(0, DISPLAY_TILES).map((c) => c.id);
}

/** The cameras a display shows now: its own list, or the automatic choice when the list is empty. */
export function shownOn(cams: CameraCfg[], summary: string[]): Set<string> {
  const known = new Set(cams.map((c) => c.id));
  const list = summary.filter((id) => known.has(id));
  return new Set(summary.length ? list.slice(0, DISPLAY_TILES) : autoSelection(cams));
}

/**
 * The summary list to store for a set of ticked cameras: in camera order, and empty when it is
 * the same as the automatic choice, so a new camera still appears without anyone ticking it.
 */
export function summaryFor(cams: CameraCfg[], ticked: Set<string>): string[] {
  const list = cams.filter((c) => ticked.has(c.id)).map((c) => c.id).slice(0, DISPLAY_TILES);
  const auto = autoSelection(cams);
  return list.length === auto.length && list.every((id, i) => id === auto[i]) ? [] : list;
}

/** The camera list as stored: order 1, 2, 3 ... in the order shown on the page. */
export function withOrder(cams: CameraCfg[]): CameraCfg[] {
  return cams.map((c, i) => ({ ...c, order: i + 1 }));
}

/** The hub's sort: order, then id. */
export function sortCameras(cams: CameraCfg[]): CameraCfg[] {
  return [...cams].sort((a, b) => a.order - b.order || (a.id < b.id ? -1 : a.id > b.id ? 1 : 0));
}

/**
 * Someone else saved (or a new camera's first clip arrived) while the page had changes. Keep my
 * edits, add the cameras that appeared meanwhile, and drop the ones removed meanwhile.
 */
export function rebaseCameras(base: CameraCfg[], fresh: CameraCfg[], draft: CameraCfg[]): CameraCfg[] {
  const baseIds = new Set(base.map((c) => c.id));
  const freshIds = new Set(fresh.map((c) => c.id));
  const kept = draft.filter((c) => freshIds.has(c.id) || !baseIds.has(c.id));
  const draftIds = new Set(draft.map((c) => c.id));
  const added = sortCameras(fresh).filter((c) => !baseIds.has(c.id) && !draftIds.has(c.id));
  return [...kept, ...added];
}

/** True when two camera lists would be stored the same. */
export function sameCameras(a: CameraCfg[], b: CameraCfg[]): boolean {
  return JSON.stringify(withOrder(a)) === JSON.stringify(withOrder(b));
}
