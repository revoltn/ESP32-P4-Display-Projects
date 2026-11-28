// JSON merge patch (RFC 7396), as the hub applies it to the configuration document.

export type Json = null | boolean | number | string | Json[] | { [key: string]: Json };

function isObject(value: unknown): value is Record<string, unknown> {
  return value !== null && typeof value === 'object' && !Array.isArray(value);
}

export function deepEqual(a: unknown, b: unknown): boolean {
  if (a === b) return true;
  if (Array.isArray(a) && Array.isArray(b)) {
    return a.length === b.length && a.every((item, i) => deepEqual(item, b[i]));
  }
  if (isObject(a) && isObject(b)) {
    const ka = Object.keys(a).filter((k) => a[k] !== undefined);
    const kb = Object.keys(b).filter((k) => b[k] !== undefined);
    return ka.length === kb.length && ka.every((k) => deepEqual(a[k], b[k]));
  }
  return false;
}

/** Apply a merge patch: objects merge key by key, null deletes, anything else replaces. */
export function applyMergePatch(target: unknown, patch: unknown): unknown {
  if (!isObject(patch)) return structuredClone(patch);
  const result: Record<string, unknown> = isObject(target) ? structuredClone(target) : {};
  for (const [key, value] of Object.entries(patch)) {
    if (value === null) delete result[key];
    else result[key] = applyMergePatch(result[key], value);
  }
  return result;
}

/**
 * The smallest merge patch that turns `base` into `next`. Arrays are replaced whole. A key that is
 * gone (or undefined) in `next` becomes null. Returns undefined when nothing changed.
 *
 * A merge patch cannot set a value to null (null means "delete"); for the hub's document that is
 * the same thing, because every nullable field defaults to null.
 */
export function diffMergePatch(base: unknown, next: unknown): unknown {
  if (deepEqual(base, next)) return undefined;
  if (!isObject(base) || !isObject(next)) return next === undefined ? null : structuredClone(next);
  const patch: Record<string, unknown> = {};
  for (const key of new Set([...Object.keys(base), ...Object.keys(next)])) {
    const before = base[key];
    const after = next[key];
    if (after === undefined) {
      if (before !== undefined) patch[key] = null;
      continue;
    }
    const sub = isObject(before) && isObject(after) ? diffMergePatch(before, after) : deepEqual(before, after) ? undefined : structuredClone(after);
    if (sub !== undefined) patch[key] = sub;
  }
  return Object.keys(patch).length ? patch : undefined;
}

export interface Change {
  path: string;
  before: unknown;
  after: unknown;
}

/** Leaf-level differences, for "what changed" lists. Arrays of objects are compared by index. */
export function listChanges(before: unknown, after: unknown, prefix = ''): Change[] {
  if (deepEqual(before, after)) return [];
  if (isObject(before) && isObject(after)) {
    const out: Change[] = [];
    for (const key of new Set([...Object.keys(before), ...Object.keys(after)])) {
      out.push(...listChanges(before[key], after[key], prefix ? `${prefix}.${key}` : key));
    }
    return out;
  }
  if (Array.isArray(before) && Array.isArray(after) && (before.some(isObject) || after.some(isObject))) {
    const out: Change[] = [];
    for (let i = 0; i < Math.max(before.length, after.length); i++) {
      out.push(...listChanges(before[i], after[i], `${prefix}.${i}`));
    }
    return out;
  }
  return [{ path: prefix || '(document)', before, after }];
}

export function getPath(doc: unknown, path: (string | number)[]): unknown {
  let node: unknown = doc;
  for (const key of path) {
    if (node === null || typeof node !== 'object') return undefined;
    node = (node as Record<string | number, unknown>)[key];
  }
  return node;
}

/** A copy of `doc` with the value at `path` replaced (undefined removes an object key). */
export function setPath(doc: unknown, path: (string | number)[], value: unknown): unknown {
  if (path.length === 0) return value;
  const [head, ...rest] = path as [string | number, ...(string | number)[]];
  if (Array.isArray(doc)) {
    const copy = [...doc];
    copy[head as number] = setPath(copy[head as number], rest, value);
    return copy;
  }
  const copy: Record<string, unknown> = isObject(doc) ? { ...doc } : {};
  const next = setPath(copy[head as string], rest, value);
  if (next === undefined) delete copy[head as string];
  else copy[head as string] = next;
  return copy;
}
