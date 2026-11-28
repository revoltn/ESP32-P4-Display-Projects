import { describe, expect, it } from 'vitest';
import { ago, duration, formatEventTime, formatIso, formatTs, partsFromLocalIso, todayInZone, zonedDayStart } from './time';

const BNE = 'Australia/Brisbane';
const utc = (iso: string) => Date.parse(iso) / 1000;

describe('the test runs far from the hub', () => {
  it('has a browser zone that is not Brisbane', () => {
    // vite.config.ts sets TZ=America/New_York for the tests: 00:00 UTC is 19:00 the day before.
    expect(new Date(Date.UTC(2026, 0, 1)).getHours()).toBe(19);
  });
});

describe('formatting in the hub zone', () => {
  // 2026-11-19 14:30:00 UTC is 00:30 on 20 Nov in Brisbane (and 09:30 on 19 Nov in New York).
  const clip = { ts: utc('2026-11-19T14:30:00Z'), start_local: '2026-11-20T00:30:00+10:00' };
  const sameDay = utc('2026-11-20T02:00:00Z'); // 12:00 on 20 Nov in Brisbane, still 19 Nov in New York

  it('uses the event start_local and the hub zone, never the browser zone', () => {
    expect(formatEventTime(clip, BNE, 'short', sameDay)).toBe('Today 00:30');
    expect(formatEventTime(clip, BNE, 'long', sameDay)).toBe('Friday 20 November 2026, 00:30:00');
    expect(formatEventTime(clip, BNE, 'time', sameDay)).toBe('00:30:00');
  });

  it('falls back to ts in the hub zone, with the same result', () => {
    const noLocal = { ts: clip.ts, start_local: null };
    expect(formatEventTime(noLocal, BNE, 'long', sameDay)).toBe('Friday 20 November 2026, 00:30:00');
    expect(formatTs(clip.ts, BNE, 'time')).toBe('00:30:00');
  });

  it('says today and yesterday by the hub calendar', () => {
    const nextDay = utc('2026-11-20T23:00:00Z'); // 09:00 on 21 Nov in Brisbane
    expect(todayInZone(BNE, nextDay)).toBe('2026-11-21');
    expect(formatEventTime(clip, BNE, 'short', nextDay)).toBe('Yesterday 00:30');
    const later = utc('2026-11-25T00:00:00Z');
    expect(formatEventTime(clip, BNE, 'short', later)).toBe('Fri 20 Nov 00:30');
    expect(formatEventTime(clip, BNE, 'short', utc('2027-01-05T00:00:00Z'))).toBe('Fri 20 Nov 2026 00:30');
  });

  it('formats the hub UTC strings in the hub zone', () => {
    expect(formatIso('2026-11-19T14:30:00Z', BNE, 'long')).toBe('Friday 20 November 2026, 00:30:00');
    expect(formatIso('2026-11-19T14:30:00Z', 'America/New_York', 'long')).toBe('Thursday 19 November 2026, 09:30:00');
    expect(formatIso(null, BNE)).toBe('');
  });

  it('reads wall-clock parts from start_local without converting', () => {
    expect(partsFromLocalIso('2026-02-03T04:05:06+10:00')).toEqual({ year: 2026, month: 2, day: 3, hour: 4, minute: 5, second: 6 });
    expect(partsFromLocalIso('nonsense')).toBeNull();
  });
});

describe('day bounds for the date filter', () => {
  it('starts a Brisbane day at 14:00 UTC the day before', () => {
    expect(zonedDayStart('2026-11-20', BNE)).toBe(utc('2026-11-19T14:00:00Z'));
  });

  it('handles zones with daylight saving', () => {
    expect(zonedDayStart('2026-03-08', 'America/New_York')).toBe(utc('2026-03-08T05:00:00Z')); // DST starts later that day
    expect(zonedDayStart('2026-03-09', 'America/New_York')).toBe(utc('2026-03-09T04:00:00Z'));
    expect(zonedDayStart('2026-10-04', 'Australia/Sydney')).toBe(utc('2026-10-03T14:00:00Z')); // AEST until 02:00
    expect(zonedDayStart('2026-10-05', 'Australia/Sydney')).toBe(utc('2026-10-04T13:00:00Z')); // AEDT
  });
});

describe('durations', () => {
  it('reads plainly', () => {
    expect(duration(4)).toBe('4 s');
    expect(duration(65)).toBe('1 min 5 s');
    expect(duration(3600 * 2 + 60 * 5)).toBe('2 h 5 min');
    expect(duration(86400 * 3 + 3600)).toBe('3 d 1 h');
    expect(ago(1000, 1010)).toBe('just now');
    expect(ago(1000, 1000 + 600)).toBe('10 min ago');
    expect(ago(1000, 1000 + 86400 * 2)).toBe('2 days ago');
  });
});
