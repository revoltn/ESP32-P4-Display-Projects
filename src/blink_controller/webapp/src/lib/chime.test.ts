import { afterEach, describe, expect, it, vi } from 'vitest';
import { fakeAudio } from '../test/audio';
import { Chime, PATTERNS, readPref, writePref } from './chime';

afterEach(() => vi.restoreAllMocks());

describe('the alert sound', () => {
  it('is two rising notes; the doorbell is ding-dong (a high note, then a lower one)', () => {
    const [a, b] = PATTERNS.alert;
    expect(b!.hz).toBeGreaterThan(a!.hz);
    const [ding, dong] = PATTERNS.doorbell;
    expect(dong!.hz).toBeLessThan(ding!.hz);
  });

  it('is silent until a gesture has unlocked it', async () => {
    const { ctx, started } = fakeAudio();
    const chime = new Chime(() => ctx);
    expect(chime.unlocked).toBe(false);
    expect(chime.play('alert')).toBe(false);
    expect(started).toHaveLength(0);
    expect(await chime.unlock()).toBe(true);
    expect(ctx.resume).toHaveBeenCalledTimes(1);
    expect(chime.unlocked).toBe(true);
    expect(chime.play('alert')).toBe(true);
    expect(started.map((s) => s.hz)).toEqual(PATTERNS.alert.map((n) => n.hz));
    expect(started[1]!.at).toBeGreaterThan(started[0]!.at); // the second note follows the first
  });

  it('plays the doorbell pattern', async () => {
    const { ctx, started } = fakeAudio('running');
    const chime = new Chime(() => ctx);
    await chime.unlock();
    chime.play('doorbell');
    expect(started.map((s) => s.hz)).toEqual(PATTERNS.doorbell.map((n) => n.hz));
  });

  it('copes with a browser that has no audio, or refuses to resume', async () => {
    expect(await new Chime(() => null).unlock()).toBe(false);
    const { ctx } = fakeAudio();
    ctx.resume.mockRejectedValue(new Error('not allowed'));
    const chime = new Chime(() => ctx);
    expect(await chime.unlock()).toBe(false);
    expect(chime.play('alert')).toBe(false);
  });
});

describe('what the browser remembers', () => {
  it('survives storage that throws', () => {
    vi.spyOn(Storage.prototype, 'getItem').mockImplementation(() => {
      throw new Error('blocked');
    });
    vi.spyOn(Storage.prototype, 'setItem').mockImplementation(() => {
      throw new Error('blocked');
    });
    expect(readPref('k')).toBeNull();
    expect(() => writePref('k', 'v')).not.toThrow();
  });
  it('reads back what it wrote', () => {
    writePref('blinkhub.test', 'on');
    expect(readPref('blinkhub.test')).toBe('on');
  });
});
