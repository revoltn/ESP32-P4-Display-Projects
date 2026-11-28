import { describe, expect, it } from 'vitest';
import { rule } from '../test/fixtures';
import {
  TEMPLATE_NAMES,
  blankDraft,
  draftFromRule,
  freeRuleId,
  personAnywhereDraft,
  ruleFromDraft,
  ruleSummary,
  slugId,
  unknownNames,
  validateDraft,
  windowText,
} from './alertRules';

describe('title templates', () => {
  it('know the names the hub accepts', () => {
    expect(TEMPLATE_NAMES).toEqual(['what', 'label', 'camera', 'camera_id', 'zones', 'time', 'date', 'event_id', 'base_url', 'rule']);
    expect(unknownNames('{what} at {camera} on {date}')).toEqual([]);
    expect(unknownNames('{what} {oops} {oops} {x.y} {}')).toEqual(['oops', 'x.y', '']);
    expect(unknownNames('no names, { not closed')).toEqual([]);
  });
});

describe('a rule draft', () => {
  it('starts as the hub would: any camera, any movement, 120 s', () => {
    expect(validateDraft({ ...blankDraft(), name: 'Anything' })).toEqual({});
    expect(blankDraft()).toMatchObject({ cameras: [], labels: [], perCamera: '120', global: '0', title: '{what} at {camera}' });
  });

  it('"Person at any camera" has the 120 s camera and 45 s global cooldowns', () => {
    const d = personAnywhereDraft();
    expect(d).toMatchObject({ id: 'person-anywhere', labels: ['person'], cameras: [], perCamera: '120', global: '45' });
    expect(validateDraft(d)).toEqual({});
    expect(ruleFromDraft(d, null)).toMatchObject({ cooldown_s: { per_camera: 120, global: 45 }, labels: ['person'], cameras: [] });
  });

  it('refuses unknown names in the title and the text, and says which', () => {
    expect(validateDraft({ ...blankDraft(), name: 'x', title: '{what} at {place}' }).title).toMatch(/Unknown name: \{place\}/);
    expect(validateDraft({ ...blankDraft(), name: 'x', body: '{a} {b}' }).body).toMatch(/Unknown names: \{a\}, \{b\}/);
  });

  it('checks the rest', () => {
    const e = validateDraft({
      ...blankDraft(),
      name: ' ',
      title: ' ',
      perCamera: '-1',
      global: 'x',
      windows: [{ days: [], start: '25:00', end: '06:00' }],
      inApp: false,
      external: false,
    });
    expect(Object.keys(e).sort()).toEqual(['delivery', 'global', 'name', 'perCamera', 'title', 'windows']);
  });

  it('keeps what the editor does not show when it saves an edit', () => {
    const stored = rule('r1', { required_zones: ['porch'], armed: 'armed', notify_on: ['new'], link: '{base_url}/x', labels: ['person'] });
    const d = { ...draftFromRule(stored), name: 'Porch person', perCamera: '30' };
    const saved = ruleFromDraft(d, stored);
    expect(saved).toMatchObject({ id: 'r1', name: 'Porch person', required_zones: ['porch'], armed: 'armed', notify_on: ['new'], link: '{base_url}/x', cooldown_s: { per_camera: 30, global: 0 } });
  });

  it('a body left empty gets the default text', () => {
    expect(ruleFromDraft({ ...blankDraft(), id: 'a', name: 'A', body: ' ' }, null).body).toBe('{what} at {camera} at {time} on {date}');
  });
});

describe('rule ids', () => {
  it('are made from the name and kept unique', () => {
    expect(slugId('Person at the Front Door!')).toBe('person-at-the-front-door');
    expect(slugId('!!!')).toBe('rule');
    expect(freeRuleId('a', ['b'])).toBe('a');
    expect(freeRuleId('a', ['a', 'a_2'])).toBe('a_3');
  });
});

describe('the list text', () => {
  it('says what a rule does in words', () => {
    const r = rule('r', {
      labels: ['person', 'vehicle'],
      cameras: ['front'],
      schedule: { windows: [{ days: ['mon', 'tue'], start: '22:00', end: '06:00' }] },
      cooldown_s: { per_camera: 120, global: 45 },
      targets: ['phone'],
    });
    expect(ruleSummary(r, () => 'Front door')).toBe('person or vehicle at Front door; Mon, Tue, 22:00 to 06:00. Cooldown 120 s per camera, 45 s overall. Tells: app and displays + phone.');
    expect(ruleSummary(rule('s', { in_app: false, external: false }), (id) => id)).toMatch(/any movement at any camera.*Tells: nobody/);
    expect(windowText({ days: ['mon', 'tue', 'wed', 'thu', 'fri', 'sat', 'sun'], start: '00:00', end: '00:00' })).toBe('every day, all day');
  });
});
