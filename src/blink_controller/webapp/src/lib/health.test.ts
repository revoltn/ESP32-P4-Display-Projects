import { describe, expect, it } from 'vitest';
import type { HealthCheck, HealthResponse } from '../api/types';
import { deliveryText, toastFromHealth, toastReducer, type Toast } from './alerts';
import { checkTitle, healthToastText, levelText, problems, shieldLevel, shieldTitle } from './health';

function check(id: string, level: HealthCheck['level'], title = checkTitle(id)): HealthCheck {
  return { id, title, level, text: `${title} says ${level}.`, since: 1_795_000_000 };
}

function health(checks: HealthCheck[], level: HealthResponse['level'] = 'ok'): HealthResponse {
  return { level, alerts: true, checked_at: 1_795_000_100, now: 1_795_000_120, checks };
}

describe('the shield', () => {
  it('is neutral until the hub answers, then takes the worst level', () => {
    expect(shieldLevel(null)).toBe('unknown');
    expect(shieldLevel(health([check('push', 'ok')]))).toBe('ok');
    expect(shieldLevel(health([check('push', 'warn')], 'warn'))).toBe('warn');
  });

  it.each([
    [null, 'Health: not known yet'],
    [health([check('push', 'ok'), check('card_space', 'unknown'), check('wifi', 'off')]), 'Health: everything is working'],
    [health([check('battery', 'warn'), check('display_offline', 'bad')], 'bad'), 'Health: 2 problems - Display offline, Camera batteries'],
    [health([check('detector', 'warn')], 'warn'), 'Health: 1 problem - Object detector'],
  ])('says it in one line (%#)', (h, text) => {
    expect(shieldTitle(h)).toBe(text);
  });

  it('lists the problems red first, then in the hub order', () => {
    const h = health([check('push', 'warn'), check('battery', 'ok'), check('wifi', 'bad'), check('detector', 'warn')], 'bad');
    expect(problems(h).map((c) => c.id)).toEqual(['wifi', 'push', 'detector']);
  });

  it('names every level in plain words', () => {
    expect(['ok', 'warn', 'bad', 'unknown', 'off'].map((l) => levelText(l as HealthCheck['level']))).toEqual([
      'OK', 'Needs attention', 'Problem', 'Unknown', 'Off',
    ]);
    expect(checkTitle('drive_removed')).toBe('Drive removed');
    expect(checkTitle('some_new_check')).toBe('some new check');
  });
});

describe('a health notice', () => {
  it('is a quiet toast of its own kind, recovered when the level is ok', () => {
    const t = toastFromHealth({ check: 'drive_removed', level: 'bad', text: 'Blink reported the drive removed.', ts: 5 }, 'Drive removed', 1000);
    expect(t).toMatchObject({ id: 'health:drive_removed:5', kind: 'health', title: 'Drive removed', text: 'Blink reported the drive removed.', level: 'bad', event: null });
    const ok = toastFromHealth({ check: 'drive_removed', level: 'ok', text: 'Recovered: back.', ts: 6 }, 'Drive removed', 1000);
    expect(ok.title).toBe('Drive removed: recovered');
    expect(healthToastText({ check: 'push', level: 'warn', text: 'x' }, 'Blink push').headline).toBe('Blink push: needs attention');
  });
});

describe('a press picture that arrives after its toast', () => {
  const base: Toast = { id: 'ev:p1', kind: 'doorbell', camera: 'door', event: 'p1', title: 'Doorbell at Door', label: null, still: null, etag: null, ts: 1, at: 1 };

  it('fills the toast that has none, and nothing else', () => {
    const other: Toast = { ...base, id: 'ev:p2', event: 'p2' };
    const state = [base, other];
    const next = toastReducer(state, { type: 'still', event: 'p1', still: 'st_1' });
    expect(next[0]!.still).toBe('st_1');
    expect(next[1]).toBe(other);
    expect(toastReducer(next, { type: 'still', event: 'p1', still: 'st_2' })).toBe(next); // never replaced
    expect(toastReducer(state, { type: 'still', event: 'gone', still: 'st_3' })).toBe(state);
  });

  it('shows its follow-up as its own delivery line', () => {
    expect(deliveryText({ target: 'phone', state: 'sent', kind: 'picture' })).toBe('phone (picture): sent');
    expect(deliveryText({ target: 'phone', state: 'retry', error: 'timeout', kind: 'picture' })).toBe('phone (picture): trying again (timeout)');
    expect(deliveryText({ target: 'phone', state: 'sent' })).toBe('phone: sent');
  });
});
