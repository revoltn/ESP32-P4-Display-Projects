import { describe, expect, it } from 'vitest';
import type { CameraCfg } from '../api/types';
import { DEFAULT_HIGHLIGHTS, autoSelection, cameraIdFor, clipOwner, freeId, matchKey, rebaseCameras, sameCameras, shownOn, summaryFor } from './cameras';

function cam(id: string, overrides: Partial<CameraCfg> = {}): CameraCfg {
  return { id, name: id, blink_name: id, type: 'camera', order: 1, visible: true, blink_id: '', highlights: DEFAULT_HIGHLIGHTS, talk_gain_db: null, ...overrides };
}

describe('names and ids, as the hub has them', () => {
  it('compares names by letters and digits only', () => {
    expect(matchKey('Back Yard')).toBe(matchKey('BackYard'));
    expect(matchKey('front_door!')).toBe('frontdoor');
  });

  it('makes the same ids as sm2.camera_id_for', () => {
    // The cases from hub/tests/test_sm2_and_tz.py.
    expect(cameraIdFor('Back_Yard')).toBe('back_yard');
    expect(cameraIdFor('Front Door!')).toBe('front_door');
    expect(cameraIdFor('CON')).toBe('cam_con');
    expect(cameraIdFor('...')).toBe('camera');
    expect(cameraIdFor('a  b')).toBe('a__b'); // one _ per character, like the hub
  });

  it('finds a free id the way the hub does', () => {
    expect(freeId('front', new Set(['front', 'front_2']))).toBe('front_3');
    expect(freeId('side', new Set(['front']))).toBe('side');
  });

  it('knows which camera a Blink name would already file clips under', () => {
    const cams = [cam('front', { blink_name: 'FrontDoor', name: 'Front' }), cam('garage')];
    expect(clipOwner(cams, 'front door')?.id).toBe('front');
    expect(clipOwner(cams, 'Garage')?.id).toBe('garage'); // by id
    expect(clipOwner(cams, 'Back Yard')).toBeUndefined();
    expect(clipOwner(cams, 'FrontDoor', 'front')).toBeUndefined();
  });
});

describe('display tiles', () => {
  const five = ['a', 'b', 'c', 'd', 'e'].map((id) => cam(id));

  it('shows the first four shown cameras while the list is empty', () => {
    expect(autoSelection(five)).toEqual(['a', 'b', 'c', 'd']);
    const withHidden = five.map((c) => (c.id === 'b' ? { ...c, visible: false } : c));
    expect([...shownOn(withHidden, [])]).toEqual(['a', 'c', 'd', 'e']);
  });

  it('stores a hand-picked set in camera order', () => {
    expect(summaryFor(five, new Set(['e', 'a']))).toEqual(['a', 'e']);
  });

  it('stores an empty list when the set is the automatic one, so new cameras still get a tile', () => {
    expect(summaryFor(five, new Set(['d', 'c', 'b', 'a']))).toEqual([]);
    expect(summaryFor(five.slice(0, 2), new Set(['a', 'b']))).toEqual([]);
  });

  it('ignores ids of cameras that no longer exist', () => {
    expect([...shownOn(five, ['zz', 'b'])]).toEqual(['b']);
  });
});

describe('a newer version while editing', () => {
  it('keeps my edits, adds cameras that arrived and drops cameras removed elsewhere', () => {
    const base = [cam('front'), cam('door'), cam('side')];
    const fresh = [cam('front'), cam('door'), cam('garage', { order: 4 })]; // side removed, garage arrived
    const draft = [cam('door', { name: 'Front door' }), cam('front'), cam('side'), cam('new')]; // reordered, renamed, added
    expect(rebaseCameras(base, fresh, draft).map((c) => [c.id, c.name])).toEqual([
      ['door', 'Front door'],
      ['front', 'front'],
      ['new', 'new'],
      ['garage', 'garage'],
    ]);
  });

  it('treats lists that differ only in stored order numbers as the same', () => {
    expect(sameCameras([cam('a', { order: 5 }), cam('b', { order: 9 })], [cam('a', { order: 1 }), cam('b', { order: 2 })])).toBe(true);
    expect(sameCameras([cam('a'), cam('b')], [cam('b'), cam('a')])).toBe(false);
  });
});
