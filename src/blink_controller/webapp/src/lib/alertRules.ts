// Alert rules in the editor: a draft with plain fields, turned into the hub's rule object. A rule
// that is edited keeps every member the editor does not show (zones, armed state, notify_on and so
// on), so the editor never silently resets something set in the configuration editor.

import type { AlertLabel, AlertRuleCfg, ScheduleWindow } from '../api/types';

/** The names a title or body may use; the hub substitutes them and refuses others (config_models.TEMPLATE_NAMES). */
export const TEMPLATE_NAMES = ['what', 'label', 'camera', 'camera_id', 'zones', 'time', 'date', 'event_id', 'base_url', 'rule'] as const;

export const TEMPLATE_HELP: Record<(typeof TEMPLATE_NAMES)[number], string> = {
  what: 'Person, Vehicle, Animal or Movement',
  label: 'person, vehicle or animal (empty for any movement)',
  camera: 'the camera’s name',
  camera_id: 'the camera’s id',
  zones: 'the zones the detection was in',
  time: 'time of day (hub zone)',
  date: 'date',
  event_id: 'the event id',
  base_url: 'the hub’s public address',
  rule: 'this rule’s name',
};

const TOKEN = /\{([^{}]*)\}/g;

/** Names in `text` that the hub would refuse. */
export function unknownNames(text: string): string[] {
  const bad: string[] = [];
  for (const m of text.matchAll(TOKEN)) {
    const name = m[1]!;
    if (!(TEMPLATE_NAMES as readonly string[]).includes(name) && !bad.includes(name)) bad.push(name);
  }
  return bad;
}

export const DAYS: ScheduleWindow['days'] = ['mon', 'tue', 'wed', 'thu', 'fri', 'sat', 'sun'];
export const DAY_TEXT: Record<string, string> = { mon: 'Mon', tue: 'Tue', wed: 'Wed', thu: 'Thu', fri: 'Fri', sat: 'Sat', sun: 'Sun' };

export interface RuleDraft {
  id: string;
  name: string;
  enabled: boolean;
  cameras: string[];
  labels: AlertLabel[];
  windows: ScheduleWindow[];
  perCamera: string;
  global: string;
  targets: string[];
  inApp: boolean;
  external: boolean;
  title: string;
  body: string;
}

const DEFAULT_BODY = '{what} at {camera} at {time} on {date}';

export function blankDraft(): RuleDraft {
  return {
    id: '',
    name: '',
    enabled: true,
    cameras: [],
    labels: [],
    windows: [],
    perCamera: '120',
    global: '0',
    targets: [],
    inApp: true,
    external: true,
    title: '{what} at {camera}',
    body: DEFAULT_BODY,
  };
}

/** The ready-made rule: a person at any camera, with a camera cooldown and a shorter one across all cameras. */
export function personAnywhereDraft(): RuleDraft {
  return { ...blankDraft(), id: 'person-anywhere', name: 'Person at any camera', labels: ['person'], perCamera: '120', global: '45' };
}

export function draftFromRule(rule: AlertRuleCfg): RuleDraft {
  return {
    id: rule.id,
    name: rule.name,
    enabled: rule.enabled,
    cameras: [...rule.cameras],
    labels: [...rule.labels],
    windows: structuredClone(rule.schedule?.windows ?? []),
    perCamera: String(rule.cooldown_s?.per_camera ?? 120),
    global: String(rule.cooldown_s?.global ?? 0),
    targets: [...rule.targets],
    inApp: rule.in_app,
    external: rule.external,
    title: rule.title,
    body: rule.body,
  };
}

export function slugId(name: string): string {
  const slug = name
    .toLowerCase()
    .replace(/[^a-z0-9]+/g, '-')
    .replace(/^-+|-+$/g, '')
    .slice(0, 60);
  return slug || 'rule';
}

export function freeRuleId(wanted: string, taken: string[]): string {
  if (!taken.includes(wanted)) return wanted;
  for (let n = 2; ; n++) {
    const id = `${wanted}_${n}`;
    if (!taken.includes(id)) return id;
  }
}

const CLOCK = /^([01]\d|2[0-3]):[0-5]\d$/;

export type DraftErrors = Partial<Record<'name' | 'title' | 'body' | 'perCamera' | 'global' | 'windows' | 'delivery', string>>;

export function validateDraft(d: RuleDraft): DraftErrors {
  const errors: DraftErrors = {};
  if (!d.name.trim()) errors.name = 'Give the rule a name.';
  else if (d.name.length > 64) errors.name = 'At most 64 characters.';
  for (const key of ['title', 'body'] as const) {
    const text = d[key];
    const max = key === 'title' ? 200 : 500;
    if (key === 'title' && !text.trim()) errors.title = 'The title cannot be empty.';
    else if (text.length > max) errors[key] = `At most ${max} characters.`;
    else {
      const bad = unknownNames(text);
      if (bad.length) errors[key] = `Unknown ${bad.length === 1 ? 'name' : 'names'}: ${bad.map((b) => `{${b}}`).join(', ')}. Use only the names listed below.`;
    }
  }
  for (const key of ['perCamera', 'global'] as const) {
    if (!/^\d+$/.test(d[key].trim())) errors[key] = 'A whole number of seconds, 0 or more.';
  }
  if (d.windows.some((w) => !CLOCK.test(w.start) || !CLOCK.test(w.end) || w.days.length === 0)) {
    errors.windows = 'Each window needs at least one day and times as hours and minutes.';
  }
  if (!d.inApp && !d.external) errors.delivery = 'Turn on at least one of: show in the app and displays, send to targets.';
  return errors;
}

/** The hub's rule: the draft's fields over `base` (the rule as stored), or over the hub's defaults for a new rule. */
export function ruleFromDraft(d: RuleDraft, base: AlertRuleCfg | null): Record<string, unknown> {
  return {
    ...(base ?? {}),
    id: d.id,
    name: d.name.trim(),
    enabled: d.enabled,
    cameras: d.cameras,
    labels: d.labels,
    schedule: { windows: d.windows },
    cooldown_s: { per_camera: Number(d.perCamera.trim()), global: Number(d.global.trim()) },
    targets: d.targets,
    in_app: d.inApp,
    external: d.external,
    title: d.title.trim(),
    body: d.body.trim() || DEFAULT_BODY,
  };
}

export function windowText(w: ScheduleWindow): string {
  const all = DAYS.every((d) => w.days.includes(d));
  const days = all ? 'every day' : DAYS.filter((d) => w.days.includes(d)).map((d) => DAY_TEXT[d]).join(', ');
  const span = w.start === w.end ? 'all day' : `${w.start} to ${w.end}`;
  return `${days}, ${span}`;
}

/** One line for the list. */
export function ruleSummary(rule: AlertRuleCfg, cameraName: (id: string) => string): string {
  const what = rule.labels.length ? rule.labels.join(' or ') : 'any movement';
  const where = rule.cameras.length ? rule.cameras.map(cameraName).join(', ') : 'any camera';
  const when = rule.schedule?.windows?.length ? `; ${rule.schedule.windows.map(windowText).join('; ')}` : '';
  const how = [rule.in_app ? 'app and displays' : null, rule.external ? (rule.targets.length ? rule.targets.join(', ') : 'all targets') : null].filter(Boolean).join(' + ');
  const cool = rule.cooldown_s;
  return `${what} at ${where}${when}. Cooldown ${cool.per_camera} s per camera${cool.global ? `, ${cool.global} s overall` : ''}. Tells: ${how || 'nobody'}.`;
}
