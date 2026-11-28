import { describe, expect, it } from 'vitest';
import { applyMergePatch, diffMergePatch, listChanges, setPath } from './mergePatch';

describe('merge patch (RFC 7396)', () => {
  const base = {
    system: { timezone: 'Australia/Brisbane', cameras: [{ id: 'front', name: 'Front' }], retention: { alert_days: 30, detection_days: 10 } },
    webapp: { users: { kim: 'viewer' }, public_url: '' },
  };

  it('sends only what changed, arrays whole, removals as null', () => {
    const next = structuredClone(base);
    next.system.retention.detection_days = 14;
    next.system.cameras[0]!.name = 'Front door';
    delete (next.webapp.users as Record<string, string>).kim;
    const patch = diffMergePatch(base, next);
    expect(patch).toEqual({
      system: { cameras: [{ id: 'front', name: 'Front door' }], retention: { detection_days: 14 } },
      webapp: { users: { kim: null } },
    });
    expect(applyMergePatch(base, patch)).toEqual(next);
  });

  it('says nothing when nothing changed', () => {
    expect(diffMergePatch(base, structuredClone(base))).toBeUndefined();
  });

  it('applies the RFC examples', () => {
    expect(applyMergePatch({ a: 'b', c: { d: 'e', f: 'g' } }, { a: 'z', c: { f: null } })).toEqual({ a: 'z', c: { d: 'e' } });
    expect(applyMergePatch({ a: [{ b: 'c' }] }, { a: [1] })).toEqual({ a: [1] });
  });

  it('lists leaf changes with dotted paths like the hub errors', () => {
    const next = setPath(base, ['system', 'cameras', 0, 'name'], 'Gate');
    expect(listChanges(base, next)).toEqual([{ path: 'system.cameras.0.name', before: 'Front', after: 'Gate' }]);
  });

  it('sets and removes by path without touching the original', () => {
    const next = setPath(base, ['webapp', 'users', 'kim'], undefined) as typeof base;
    expect(next.webapp.users).toEqual({});
    expect(base.webapp.users).toEqual({ kim: 'viewer' });
  });
});
