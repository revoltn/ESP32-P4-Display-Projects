import { vi } from 'vitest';
import type { AudioLike } from '../lib/chime';

/** A stand-in AudioContext that records the notes it is asked to play. */
export function fakeAudio(initial = 'suspended') {
  const started: { hz: number; at: number }[] = [];
  const ctx: AudioLike & { resume: ReturnType<typeof vi.fn> } = {
    state: initial,
    currentTime: 10,
    destination: {},
    resume: vi.fn(async () => {
      ctx.state = 'running';
    }),
    createOscillator: () => {
      const osc = {
        type: '',
        frequency: { value: 0 },
        connect: () => undefined,
        start: (when?: number) => started.push({ hz: osc.frequency.value, at: when ?? 0 }),
        stop: () => undefined,
      };
      return osc;
    },
    createGain: () => ({
      gain: { setValueAtTime: () => undefined, linearRampToValueAtTime: () => undefined, exponentialRampToValueAtTime: () => undefined },
      connect: () => undefined,
    }),
  };
  return { ctx, started };
}
