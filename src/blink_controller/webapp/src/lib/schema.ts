// Reading the hub's configuration schema (JSON Schema 2020-12 from Pydantic) for the generated
// settings form: what kind of control each node gets, its label, defaults for new items, and the
// checks the form runs before the hub sees a change (the hub checks again; it has the last word).

import type { JsonSchema } from '../api/types';

export type FieldKind =
  | { k: 'object'; schema: JsonSchema }
  | { k: 'map'; schema: JsonSchema; value: JsonSchema; keyPattern: string | null }
  | { k: 'nullable'; schema: JsonSchema; inner: JsonSchema }
  | { k: 'stringOrList'; schema: JsonSchema }
  | { k: 'enum'; schema: JsonSchema; options: unknown[] }
  | { k: 'const'; schema: JsonSchema }
  | { k: 'string'; schema: JsonSchema }
  | { k: 'number'; schema: JsonSchema; integer: boolean }
  | { k: 'boolean'; schema: JsonSchema }
  | { k: 'enumList'; schema: JsonSchema; options: unknown[] }
  | { k: 'primitiveList'; schema: JsonSchema; item: JsonSchema }
  | { k: 'objectList'; schema: JsonSchema; item: JsonSchema }
  | { k: 'json'; schema: JsonSchema };

/** Follow a "#/$defs/X" reference; keywords beside the reference (default, description) win. */
export function resolve(schema: JsonSchema | undefined, root: JsonSchema): JsonSchema {
  if (!schema) return {};
  if (!schema.$ref) return schema;
  const name = schema.$ref.startsWith('#/$defs/') ? schema.$ref.slice('#/$defs/'.length) : null;
  const target = name ? root.$defs?.[name] : undefined;
  const { $ref: _ref, ...rest } = schema;
  return { ...resolve(target, root), ...rest };
}

function typeOf(s: JsonSchema): string | undefined {
  return Array.isArray(s.type) ? s.type.find((t) => t !== 'null') : s.type;
}

export function classify(input: JsonSchema, root: JsonSchema): FieldKind {
  const s = resolve(input, root);
  if (s.anyOf) {
    const branches = s.anyOf.map((b) => resolve(b, root));
    const nonNull = branches.filter((b) => b.type !== 'null');
    if (nonNull.length === 1 && nonNull.length < branches.length) return { k: 'nullable', schema: s, inner: nonNull[0]! };
    const isStringList = (b: JsonSchema) => b.type === 'array' && resolve(b.items, root).type === 'string';
    if (branches.length === 2 && branches.some((b) => b.type === 'string') && branches.some(isStringList)) return { k: 'stringOrList', schema: s };
    return { k: 'json', schema: s };
  }
  if (s.const !== undefined) return { k: 'const', schema: s };
  if (Array.isArray(s.enum)) return { k: 'enum', schema: s, options: s.enum };
  switch (typeOf(s)) {
    case 'object': {
      if (s.properties) return { k: 'object', schema: s };
      if (s.patternProperties) {
        const [pattern, value] = Object.entries(s.patternProperties)[0] ?? [null, {}];
        return { k: 'map', schema: s, value: value as JsonSchema, keyPattern: pattern };
      }
      if (s.additionalProperties && typeof s.additionalProperties === 'object') {
        return { k: 'map', schema: s, value: s.additionalProperties, keyPattern: null };
      }
      return { k: 'json', schema: s };
    }
    case 'array': {
      if (s.prefixItems) return { k: 'json', schema: s };
      const item = resolve(s.items, root);
      if (Array.isArray(item.enum)) return { k: 'enumList', schema: s, options: item.enum };
      const t = typeOf(item);
      if (t === 'string' || t === 'number' || t === 'integer') return { k: 'primitiveList', schema: s, item };
      if (t === 'object' && item.properties) return { k: 'objectList', schema: s, item };
      return { k: 'json', schema: s };
    }
    case 'string':
      return { k: 'string', schema: s };
    case 'integer':
      return { k: 'number', schema: s, integer: true };
    case 'number':
      return { k: 'number', schema: s, integer: false };
    case 'boolean':
      return { k: 'boolean', schema: s };
    default:
      return { k: 'json', schema: s };
  }
}

/** A value for a new item: the schema's default, else an empty value of the right type. */
export function makeDefault(input: JsonSchema, root: JsonSchema): unknown {
  const s = resolve(input, root);
  if ('default' in s) return structuredClone(s.default);
  const kind = classify(s, root);
  switch (kind.k) {
    case 'object': {
      const out: Record<string, unknown> = {};
      for (const [key, prop] of Object.entries(s.properties ?? {})) {
        const value = makeDefault(prop, root);
        if (value !== undefined) out[key] = value;
      }
      return out;
    }
    case 'map':
      return {};
    case 'nullable':
      return null;
    case 'enum':
      return kind.options[0];
    case 'const':
      return s.const;
    case 'string':
    case 'stringOrList':
      return '';
    case 'number':
      if (s.minimum !== undefined) return s.minimum;
      if (s.exclusiveMinimum !== undefined) return kind.integer ? s.exclusiveMinimum + 1 : s.exclusiveMinimum;
      return 0;
    case 'boolean':
      return false;
    case 'enumList':
    case 'primitiveList':
    case 'objectList':
      return [];
    default:
      return undefined;
  }
}

// ---- labels -------------------------------------------------------------------------------------------

const LABELS: Record<string, string> = {
  esp_devices: 'Displays',
  webapp: 'Web app',
  system: 'System',
  live: 'Live view',
  card: 'Display card (microSD)',
  detection: 'Detection in zones',
  retention: 'Keeping clips on the share',
  blink_name: 'Name in Blink',
  share_network_path: 'Share network path',
  push_events: 'Blink push notifications',
  fps_max: 'Frames per second, at most',
  tz: 'Time zone',
  timezone: 'Time zone',
  public_url: 'Public address',
  trusted_proxies: 'Trusted proxies',
  default_role: 'Role for other signed-in users',
  summary_cameras: 'Cameras on the summary screen',
  auto_open_doorbell: 'Open live view on a doorbell press',
  wake_on_motion: 'Wake the screen on motion',
  archive_backup_folder: 'Also archive blink_backup/',
  cleanup_window: 'Clean-up window',
  alert_rules: 'Alert rules',
  alert_targets: 'Alert targets',
  snooze_until: 'Snoozed until',
  drawn_on: 'Drawn on',
  sha256: 'SHA-256',
};

const UNITS: Record<string, string> = { s: 'seconds', min: 'minutes', gb: 'GB', mb: 'MB', pct: '%' };

export function labelFor(key: string): string {
  if (LABELS[key]) return LABELS[key]!;
  const words = key.split('_').filter(Boolean);
  let unit = '';
  const last = words[words.length - 1];
  if (words.length > 1 && last && UNITS[last]) {
    unit = ` (${UNITS[last]})`;
    words.pop();
  }
  const text = words.join(' ');
  return text.charAt(0).toUpperCase() + text.slice(1) + unit;
}

// ---- checks -------------------------------------------------------------------------------------------

export interface FieldError {
  path: string;
  msg: string;
}

const PATTERN_HINTS: [string, string][] = [
  ['^[a-z0-9][a-z0-9_-]{0,63}$', 'Use lower-case letters, digits, - and _, starting with a letter or digit (up to 64).'],
  ['^[A-Za-z0-9][A-Za-z0-9_-]{0,63}$', 'Use letters, digits, - and _, starting with a letter or digit (up to 64).'],
  ['^([01]\\d|2[0-3]):[0-5]\\d$', 'Use HH:MM, for example 06:30.'],
  ['^([01]\\d|2[0-3]):[0-5]\\d-([01]\\d|2[0-3]):[0-5]\\d$', 'Use HH:MM-HH:MM, for example 03:00-04:00.'],
  ['^(([01]\\d|2[0-3]):[0-5]\\d-([01]\\d|2[0-3]):[0-5]\\d)?$', 'Use HH:MM-HH:MM, for example 23:00-06:30, or leave it empty.'],
  ['^#[0-9a-fA-F]{6}$', 'Use a colour like #ff9900.'],
  ['^[A-Za-z0-9_.-]+$', "Use letters, digits, '.', '-' and '_'."],
  ['^[A-Za-z0-9_-]+$', "Use letters, digits, '-' and '_'."],
];

export function patternHint(pattern: string): string {
  return PATTERN_HINTS.find(([p]) => p === pattern)?.[1] ?? `Must match ${pattern}.`;
}

function testPattern(pattern: string, value: string): boolean {
  try {
    return new RegExp(pattern, 'u').test(value);
  } catch {
    return true; // a pattern this browser cannot read: leave it to the hub
  }
}

function isObject(v: unknown): v is Record<string, unknown> {
  return v !== null && typeof v === 'object' && !Array.isArray(v);
}

export function pathKey(path: (string | number)[]): string {
  return path.join('.');
}

export function checkPrimitive(value: unknown, s: JsonSchema, kind: FieldKind['k']): string | null {
  switch (kind) {
    case 'string': {
      if (typeof value !== 'string') return 'Enter some text.';
      if (s.minLength !== undefined && value.length < s.minLength) return s.minLength === 1 ? 'Must not be empty.' : `At least ${s.minLength} characters.`;
      if (s.maxLength !== undefined && value.length > s.maxLength) return `At most ${s.maxLength} characters.`;
      if (s.pattern && !testPattern(s.pattern, value)) return patternHint(s.pattern);
      return null;
    }
    case 'number': {
      if (typeof value !== 'number' || !Number.isFinite(value)) return 'Enter a number.';
      if (s.type === 'integer' && !Number.isInteger(value)) return 'Enter a whole number.';
      if (s.minimum !== undefined && value < s.minimum) return `At least ${s.minimum}.`;
      if (s.maximum !== undefined && value > s.maximum) return `At most ${s.maximum}.`;
      if (s.exclusiveMinimum !== undefined && value <= s.exclusiveMinimum) return `More than ${s.exclusiveMinimum}.`;
      if (s.exclusiveMaximum !== undefined && value >= s.exclusiveMaximum) return `Less than ${s.exclusiveMaximum}.`;
      return null;
    }
    case 'boolean':
      return typeof value === 'boolean' ? null : 'Choose yes or no.';
    default:
      return null;
  }
}

/** Every problem the form can see in `value`, keyed by dotted path like the hub's error `loc`. */
export function validate(value: unknown, input: JsonSchema, root: JsonSchema, path: (string | number)[] = []): FieldError[] {
  const kind = classify(input, root);
  const s = kind.schema;
  const here = pathKey(path) || '(document)';
  const err = (msg: string): FieldError[] => [{ path: here, msg }];
  switch (kind.k) {
    case 'object': {
      if (!isObject(value)) return err('Missing.');
      const out: FieldError[] = [];
      for (const key of s.required ?? []) {
        if (value[key] === undefined) out.push({ path: pathKey([...path, key]), msg: 'Required.' });
      }
      for (const [key, prop] of Object.entries(s.properties ?? {})) {
        if (value[key] !== undefined) out.push(...validate(value[key], prop, root, [...path, key]));
      }
      return out;
    }
    case 'map': {
      if (!isObject(value)) return err('Missing.');
      const out: FieldError[] = [];
      for (const [key, item] of Object.entries(value)) {
        if (kind.keyPattern && !testPattern(kind.keyPattern, key)) out.push({ path: pathKey([...path, key]), msg: `“${key}”: ${patternHint(kind.keyPattern)}` });
        out.push(...validate(item, kind.value, root, [...path, key]));
      }
      return out;
    }
    case 'nullable':
      return value === null || value === undefined ? [] : validate(value, kind.inner, root, path);
    case 'stringOrList':
      if (typeof value === 'string') return [];
      if (Array.isArray(value) && value.every((v) => typeof v === 'string')) return [];
      return err('Enter one or more names.');
    case 'enum':
      return kind.options.some((o) => o === value) ? [] : err('Choose one of the options.');
    case 'const':
      return value === s.const ? [] : err(`Must be ${String(s.const)}.`);
    case 'string':
    case 'number':
    case 'boolean': {
      const msg = checkPrimitive(value, s, kind.k);
      return msg ? err(msg) : [];
    }
    case 'enumList':
    case 'primitiveList':
    case 'objectList': {
      if (!Array.isArray(value)) return err('Missing.');
      const out: FieldError[] = [];
      if (s.minItems !== undefined && value.length < s.minItems) out.push({ path: here, msg: `Needs at least ${s.minItems}.` });
      if (s.maxItems !== undefined && value.length > s.maxItems) out.push({ path: here, msg: `At most ${s.maxItems}.` });
      value.forEach((item, i) => {
        if (kind.k === 'enumList') {
          if (!kind.options.includes(item)) out.push({ path: pathKey([...path, i]), msg: 'Not one of the options.' });
        } else if (kind.k === 'primitiveList') {
          const itemKind = classify(kind.item, root).k;
          const msg = checkPrimitive(item, kind.item, itemKind);
          if (msg) out.push({ path: pathKey([...path, i]), msg });
        } else {
          out.push(...validate(item, kind.item, root, [...path, i]));
        }
      });
      return out;
    }
    case 'json':
      return [];
  }
}

/** Group errors by path for quick lookup. */
export function errorMap(errors: FieldError[]): Map<string, string[]> {
  const map = new Map<string, string[]>();
  for (const e of errors) map.set(e.path, [...(map.get(e.path) ?? []), e.msg]);
  return map;
}

/** Errors at or under a path (for "this section has problems"). */
export function errorsUnder(errors: Map<string, string[]>, path: (string | number)[]): number {
  const prefix = pathKey(path);
  let n = 0;
  for (const [key, msgs] of errors) if (!prefix || key === prefix || key.startsWith(`${prefix}.`)) n += msgs.length;
  return n;
}
