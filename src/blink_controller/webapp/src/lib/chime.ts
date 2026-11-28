// The alert sound, made with WebAudio: no file, nothing to download. An alert is two rising notes,
// a doorbell press a "ding-dong" (a high note, then a lower one). Browsers keep audio silent until
// the person has used the page once, so `unlock()` is called from a user gesture and `play()` does
// nothing before that.

export type ChimePattern = 'alert' | 'doorbell';

export interface Note {
  hz: number;
  /** Seconds after the start. */
  at: number;
  /** Seconds the note lasts, including its fade. */
  len: number;
}

export const PATTERNS: Record<ChimePattern, Note[]> = {
  alert: [
    { hz: 659.25, at: 0, len: 0.32 }, // E5
    { hz: 880, at: 0.18, len: 0.5 }, // A5, rising
  ],
  doorbell: [
    { hz: 784, at: 0, len: 0.45 }, // G5: ding
    { hz: 587.33, at: 0.4, len: 0.8 }, // D5: dong
  ],
};

const PEAK = 0.18;

export interface AudioLike {
  state: string;
  currentTime: number;
  destination: unknown;
  resume(): Promise<void>;
  createOscillator(): {
    type: string;
    frequency: { value: number };
    connect(node: unknown): unknown;
    start(when?: number): void;
    stop(when?: number): void;
  };
  createGain(): {
    gain: {
      setValueAtTime(v: number, t: number): unknown;
      linearRampToValueAtTime(v: number, t: number): unknown;
      exponentialRampToValueAtTime(v: number, t: number): unknown;
    };
    connect(node: unknown): unknown;
  };
}

export type AudioFactory = () => AudioLike | null;

function defaultFactory(): AudioLike | null {
  const w = window as unknown as { AudioContext?: new () => AudioLike; webkitAudioContext?: new () => AudioLike };
  const Ctor = w.AudioContext ?? w.webkitAudioContext;
  if (!Ctor) return null;
  try {
    return new Ctor();
  } catch {
    return null;
  }
}

export class Chime {
  private ctx: AudioLike | null = null;
  private readonly make: AudioFactory;

  constructor(factory: AudioFactory = defaultFactory) {
    this.make = factory;
  }

  /** True once the browser lets this page make sound. */
  get unlocked(): boolean {
    return this.ctx !== null && this.ctx.state === 'running';
  }

  /** Call from a click, key press or touch. Returns whether sound is possible now. */
  async unlock(): Promise<boolean> {
    if (!this.ctx) this.ctx = this.make();
    if (!this.ctx) return false;
    if (this.ctx.state !== 'running') {
      try {
        await this.ctx.resume();
      } catch {
        return false;
      }
    }
    return this.ctx.state === 'running';
  }

  /** Play a pattern; silently nothing when sound is not unlocked. Returns whether it started. */
  play(pattern: ChimePattern, volume = 1): boolean {
    const ctx = this.ctx;
    if (!ctx || ctx.state !== 'running') return false;
    const t0 = ctx.currentTime + 0.02;
    for (const note of PATTERNS[pattern]) {
      const osc = ctx.createOscillator();
      const gain = ctx.createGain();
      osc.type = 'sine';
      osc.frequency.value = note.hz;
      const start = t0 + note.at;
      gain.gain.setValueAtTime(0.0001, start);
      gain.gain.linearRampToValueAtTime(PEAK * volume, start + 0.015);
      gain.gain.exponentialRampToValueAtTime(0.0001, start + note.len);
      osc.connect(gain);
      gain.connect(ctx.destination);
      osc.start(start);
      osc.stop(start + note.len + 0.05);
    }
    return true;
  }
}

/** The one shared instance; tests make their own with a fake AudioContext. */
export const chime = new Chime();

// ---- what this browser remembers ---------------------------------------------------------------------

/** localStorage may be absent or throw (private windows, blocked data): everything here survives that. */
export function readPref(key: string): string | null {
  try {
    return window.localStorage.getItem(key);
  } catch {
    return null;
  }
}

export function writePref(key: string, value: string): void {
  try {
    window.localStorage.setItem(key, value);
  } catch {
    // not remembered; the page works without
  }
}

export const SOUND_KEY = 'blinkhub.alerts.sound';
export const DESKTOP_KEY = 'blinkhub.alerts.desktop';
