// Times are shown in the hub's zone (system.timezone, e.g. Australia/Brisbane), never the
// browser's: someone checking the cameras from abroad must see the times the house sees.

export interface Parts {
  year: number;
  month: number; // 1-12
  day: number;
  hour: number;
  minute: number;
  second: number;
}

const WEEKDAYS = ['Sun', 'Mon', 'Tue', 'Wed', 'Thu', 'Fri', 'Sat'];
const WEEKDAYS_LONG = ['Sunday', 'Monday', 'Tuesday', 'Wednesday', 'Thursday', 'Friday', 'Saturday'];
const MONTHS = ['Jan', 'Feb', 'Mar', 'Apr', 'May', 'Jun', 'Jul', 'Aug', 'Sep', 'Oct', 'Nov', 'Dec'];
const MONTHS_LONG = ['January', 'February', 'March', 'April', 'May', 'June', 'July', 'August', 'September', 'October', 'November', 'December'];

const LOCAL_ISO = /^(\d{4})-(\d{2})-(\d{2})T(\d{2}):(\d{2}):(\d{2})/;

/** The wall-clock parts of an ISO time that carries its own offset (the hub's `start_local`). */
export function partsFromLocalIso(text: string): Parts | null {
  const m = LOCAL_ISO.exec(text);
  if (!m) return null;
  const [, y, mo, d, h, mi, s] = m;
  return { year: +y!, month: +mo!, day: +d!, hour: +h!, minute: +mi!, second: +s! };
}

const formatters = new Map<string, Intl.DateTimeFormat>();

function zoneFormatter(timeZone: string): Intl.DateTimeFormat {
  let f = formatters.get(timeZone);
  if (!f) {
    f = new Intl.DateTimeFormat('en-GB', {
      timeZone,
      hourCycle: 'h23',
      year: 'numeric',
      month: '2-digit',
      day: '2-digit',
      hour: '2-digit',
      minute: '2-digit',
      second: '2-digit',
    });
    formatters.set(timeZone, f);
  }
  return f;
}

/** Wall-clock parts of an instant (epoch seconds) in a zone. */
export function partsInZone(epochS: number, timeZone: string): Parts {
  const out: Record<string, number> = {};
  for (const p of zoneFormatter(timeZone).formatToParts(new Date(epochS * 1000))) {
    if (p.type !== 'literal') out[p.type] = Number(p.value);
  }
  return {
    year: out.year ?? 1970,
    month: out.month ?? 1,
    day: out.day ?? 1,
    hour: (out.hour ?? 0) % 24,
    minute: out.minute ?? 0,
    second: out.second ?? 0,
  };
}

function pad(n: number): string {
  return n < 10 ? `0${n}` : String(n);
}

function weekday(p: Parts): number {
  return new Date(Date.UTC(p.year, p.month - 1, p.day)).getUTCDay();
}

export function dateKey(p: Parts): string {
  return `${p.year}-${pad(p.month)}-${pad(p.day)}`;
}

/** YYYY-MM-DD in the zone at the given instant (default: now). */
export function todayInZone(timeZone: string, nowS: number = Date.now() / 1000): string {
  return dateKey(partsInZone(nowS, timeZone));
}

function addDays(key: string, days: number): string {
  const [y, m, d] = key.split('-').map(Number);
  const t = new Date(Date.UTC(y!, m! - 1, d! + days));
  return `${t.getUTCFullYear()}-${pad(t.getUTCMonth() + 1)}-${pad(t.getUTCDate())}`;
}

export type TimeStyle = 'short' | 'long' | 'time';

/**
 * - short: "Today 00:30", "Yesterday 21:05", "Wed 18 Nov 10:11", with the year when not this year
 * - long:  "Friday 20 November 2026, 00:30:00"
 * - time:  "00:30:00"
 */
export function formatParts(p: Parts, style: TimeStyle, today: string): string {
  const hm = `${pad(p.hour)}:${pad(p.minute)}`;
  const hms = `${hm}:${pad(p.second)}`;
  if (style === 'time') return hms;
  if (style === 'long') {
    return `${WEEKDAYS_LONG[weekday(p)]} ${p.day} ${MONTHS_LONG[p.month - 1]} ${p.year}, ${hms}`;
  }
  const key = dateKey(p);
  if (key === today) return `Today ${hm}`;
  if (key === addDays(today, -1)) return `Yesterday ${hm}`;
  const year = today.slice(0, 4) === String(p.year) ? '' : ` ${p.year}`;
  return `${WEEKDAYS[weekday(p)]} ${p.day} ${MONTHS[p.month - 1]}${year} ${hm}`;
}

/** An instant (epoch seconds) in the hub's zone. */
export function formatTs(epochS: number | null | undefined, timeZone: string, style: TimeStyle = 'short', nowS?: number): string {
  if (epochS === null || epochS === undefined || !Number.isFinite(epochS)) return '';
  return formatParts(partsInZone(epochS, timeZone), style, todayInZone(timeZone, nowS));
}

/** An ISO 8601 instant (the hub's UTC strings, e.g. last_seen) in the hub's zone. */
export function formatIso(iso: string | null | undefined, timeZone: string, style: TimeStyle = 'short', nowS?: number): string {
  if (!iso) return '';
  const ms = Date.parse(iso);
  if (Number.isNaN(ms)) return iso;
  return formatTs(ms / 1000, timeZone, style, nowS);
}

/** An event's start. Uses the hub's own local time (`start_local`), falling back to `ts`. */
export function formatEventTime(
  ev: { ts: number; start_local: string | null },
  timeZone: string,
  style: TimeStyle = 'short',
  nowS?: number,
): string {
  const p = ev.start_local ? partsFromLocalIso(ev.start_local) : null;
  if (!p) return formatTs(ev.ts, timeZone, style, nowS);
  return formatParts(p, style, todayInZone(timeZone, nowS));
}

/**
 * The instant (epoch seconds) when a calendar day starts in a zone: "2026-11-20" in
 * Australia/Brisbane is 2026-11-19T14:00:00Z. Used for the events date filter.
 */
export function zonedDayStart(day: string, timeZone: string): number {
  const [y, m, d] = day.split('-').map(Number);
  const wall = Date.UTC(y!, m! - 1, d!) / 1000;
  // Guess the offset at that wall time, then correct once for a change of offset (DST).
  let guess = wall;
  for (let i = 0; i < 3; i++) {
    const p = partsInZone(guess, timeZone);
    const seenAsUtc = Date.UTC(p.year, p.month - 1, p.day, p.hour, p.minute, p.second) / 1000;
    const offset = seenAsUtc - guess;
    const next = wall - offset;
    if (next === guess) break;
    guess = next;
  }
  return guess;
}

/**
 * The instant (epoch seconds) of a wall-clock time in a zone: 18:03 on 2026-11-28 in Australia/Brisbane is
 * 08:03 UTC. A time that does not exist (skipped by a DST change) lands just after the gap.
 */
export function zonedWallToEpoch(p: Parts, timeZone: string): number {
  const wall = Date.UTC(p.year, p.month - 1, p.day, p.hour, p.minute, p.second) / 1000;
  let guess = wall;
  for (let i = 0; i < 3; i++) {
    const q = partsInZone(guess, timeZone);
    const seenAsUtc = Date.UTC(q.year, q.month - 1, q.day, q.hour, q.minute, q.second) / 1000;
    const next = wall - (seenAsUtc - guess);
    if (next === guess) break;
    guess = next;
  }
  return guess;
}

/** A calendar day `days` after (or before) YYYY-MM-DD. */
export function shiftDay(day: string, days: number): string {
  return addDays(day, days);
}

/** The next calendar day, for an exclusive end of range. */
export function nextDay(day: string): string {
  return addDays(day, 1);
}

/** "3 min ago", "2 h ago", "5 days ago". Zone independent. */
export function ago(epochS: number | null | undefined, nowS: number = Date.now() / 1000): string {
  if (epochS === null || epochS === undefined) return '';
  const s = Math.max(0, Math.round(nowS - epochS));
  if (s < 45) return 'just now';
  if (s < 90) return '1 min ago';
  if (s < 3600) return `${Math.round(s / 60)} min ago`;
  if (s < 5400) return '1 h ago';
  if (s < 86400) return `${Math.round(s / 3600)} h ago`;
  const days = Math.round(s / 86400);
  return days === 1 ? '1 day ago' : `${days} days ago`;
}

export function isoToEpoch(iso: string | null | undefined): number | null {
  if (!iso) return null;
  const ms = Date.parse(iso);
  return Number.isNaN(ms) ? null : ms / 1000;
}

/** "1 h 5 min", "42 s". */
export function duration(seconds: number | null | undefined): string {
  if (seconds === null || seconds === undefined || !Number.isFinite(seconds)) return '';
  const s = Math.round(seconds);
  if (s < 60) return `${s} s`;
  const m = Math.floor(s / 60);
  if (m < 60) return s % 60 ? `${m} min ${s % 60} s` : `${m} min`;
  const h = Math.floor(m / 60);
  const d = Math.floor(h / 24);
  if (d >= 1) return `${d} d ${h % 24} h`;
  return m % 60 ? `${h} h ${m % 60} min` : `${h} h`;
}
