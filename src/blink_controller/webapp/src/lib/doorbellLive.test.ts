import { describe, expect, it } from 'vitest';
import { autoCloseLeftS, autoCloseText, autoOpenSkip, doorbellLimitS, DOORBELL_STALE_S, type AutoOpenInput } from './doorbellLive';

const NOW = 1_795_000_000_000;
const fresh: AutoOpenInput = { on: true, visible: true, liveOpen: false, repeat: false, tsS: NOW / 1000 - 2, nowMs: NOW };

describe('the doorbell limit', () => {
  it('is 60 s when the hub does not say, and stays within 15 to 300', () => {
    expect(doorbellLimitS(undefined)).toBe(60);
    expect(doorbellLimitS(null)).toBe(60);
    expect(doorbellLimitS(Number.NaN)).toBe(60);
    expect(doorbellLimitS('45')).toBe(60);
    expect(doorbellLimitS(45)).toBe(45);
    expect(doorbellLimitS(5)).toBe(15);
    expect(doorbellLimitS(900)).toBe(300);
  });
});

describe('when a doorbell message opens live view by itself', () => {
  it('opens for a fresh press with the switch on, the page in view and nothing live', () => {
    expect(autoOpenSkip(fresh)).toBeNull();
    expect(autoOpenSkip({ ...fresh, tsS: NOW / 1000 - DOORBELL_STALE_S })).toBeNull();
  });

  it('never with the switch off, in a hidden tab, over another live view, for a repeat or an old press', () => {
    expect(autoOpenSkip({ ...fresh, on: false })).toBe('off');
    expect(autoOpenSkip({ ...fresh, visible: false })).toBe('hidden');
    expect(autoOpenSkip({ ...fresh, liveOpen: true })).toBe('open');
    expect(autoOpenSkip({ ...fresh, repeat: true })).toBe('repeat');
    expect(autoOpenSkip({ ...fresh, tsS: NOW / 1000 - 31 })).toBe('stale');
    expect(autoOpenSkip({ ...fresh, tsS: Number.NaN })).toBe('stale');
  });
});

describe('the auto-close clock', () => {
  it('counts whole seconds down from the limit and stops at 0', () => {
    const counting = { kind: 'counting', from: NOW } as const;
    expect(autoCloseLeftS(counting, 60, NOW)).toBe(60);
    expect(autoCloseLeftS(counting, 60, NOW + 400)).toBe(60);
    expect(autoCloseLeftS(counting, 60, NOW + 1000)).toBe(59);
    expect(autoCloseLeftS(counting, 60, NOW + 60_000)).toBe(0);
    expect(autoCloseLeftS(counting, 60, NOW + 90_000)).toBe(0);
    expect(autoCloseLeftS({ kind: 'waiting' }, 60, NOW)).toBeNull();
    expect(autoCloseLeftS({ kind: 'staying' }, 60, NOW)).toBeNull();
  });

  it('says what will happen', () => {
    expect(autoCloseText({ kind: 'waiting' }, 60, NOW)).toBe('Opened by the doorbell - closes 60 s after the picture starts');
    expect(autoCloseText({ kind: 'counting', from: NOW }, 60, NOW + 18_000)).toBe('Opened by the doorbell - closes in 42 s');
    expect(autoCloseText({ kind: 'staying' }, 60, NOW)).toBe('Staying open');
  });
});
