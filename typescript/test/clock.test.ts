// The device-to-host clock mapping against values computed by the Python
// SDK (scripts/gen-fixtures.py), plus the rules for boots and state.
import { describe, expect, it } from 'vitest';

import { DeviceClock, RingError } from '../src/index.js';
import type { ClockProbe } from '../src/index.js';
import { readText } from './helpers.js';

interface Golden {
  clock: {
    passive: { label: string; bootId: string; observations: { tDevUs: number; arrivalMs: number }[]; hostS: number[] }[];
    calibration: {
      label: string;
      bootId: string;
      queries: number[];
      steps: {
        probes: ClockProbe[];
        error?: string;
        expected?: {
          offsetUs: number;
          rttUs: number;
          calibrationId: number;
          slope: number;
          interceptMs: number;
          calibratedAtMs: number;
          uncertaintyUs: number;
          driftPpm: number | null;
          selected: boolean[];
        };
        hostS?: number[];
      }[];
    }[];
  };
}

const golden = (JSON.parse(readText('./fixtures/golden.json')) as Golden).clock;

// Host times are compared in seconds to a nanosecond.
const DIGITS = 9;

describe('passive mapping follows the Python SDK', () => {
  it.each(golden.passive)('$label', (c) => {
    const clock = new DeviceClock(0);
    clock.setBoot(c.bootId);
    c.observations.forEach((o, i) => {
      clock.observe(o.tDevUs, o.arrivalMs);
      expect(clock.map(o.tDevUs) / 1000, `observation ${i}`).toBeCloseTo(c.hostS[i]!, DIGITS);
    });
    expect(clock.calibrationId).toBe(0);
    expect(clock.snapshot().state).toBe('unsynced');
  });
});

describe('calibration follows the Python SDK', () => {
  it.each(golden.calibration)('$label', (c) => {
    const clock = new DeviceClock(0);
    clock.setBoot(c.bootId);
    for (const step of c.steps) {
      if (step.error !== undefined) {
        expect(() => clock.calibrate(step.probes)).toThrow(step.error);
        continue;
      }
      const want = step.expected!;
      const sync = clock.calibrate(step.probes);
      expect(sync.calibrationId).toBe(want.calibrationId);
      expect(sync.method).toBe('four_timestamp');
      expect(sync.bootId).toBe(c.bootId);
      expect(sync.offsetUs / 1e6).toBeCloseTo(want.offsetUs / 1e6, DIGITS);
      expect(sync.rttUs / 1e6).toBeCloseTo(want.rttUs / 1e6, DIGITS);
      expect(sync.slope).toBeCloseTo(want.slope, 12);
      expect(sync.interceptMs / 1000).toBeCloseTo(want.interceptMs / 1000, DIGITS);
      expect(sync.calibratedAtMs / 1000).toBeCloseTo(want.calibratedAtMs / 1000, DIGITS);
      expect(sync.uncertaintyUs / 1e6).toBeCloseTo(want.uncertaintyUs / 1e6, DIGITS);
      if (want.driftPpm === null) expect(sync.driftPpm).toBeNull();
      else expect(sync.driftPpm).toBeCloseTo(want.driftPpm, 6);
      expect(sync.probes.map((p) => p.selected)).toEqual(want.selected);
      expect(c.queries.map((t) => clock.map(t) / 1000)).toEqual(step.hostS!.map((v) => expect.closeTo(v, DIGITS)));
      expect(clock.calibration).toBe(sync);
    }
  });
});

describe('device clock', () => {
  const BOOT = '00000000000000aa';
  const probe = (devS: number, hostS: number, bootId = BOOT): ClockProbe => ({
    hostSentMs: hostS * 1000 - 4,
    hostReceivedMs: hostS * 1000 + 4,
    devReceivedUs: devS * 1e6,
    devSentUs: devS * 1e6 + 100,
    bootId,
  });

  it('reports host times on the Date.now() scale by default', () => {
    const clock = new DeviceClock();
    clock.observe(1_000_000, performance.now());
    expect(Math.abs(clock.map(1_000_000) - Date.now())).toBeLessThan(1000);
    expect(new DeviceClock(1234).wallDeltaMs).toBe(1234);
  });

  it('an active calibration is not pulled by packet arrival times', () => {
    const clock = new DeviceClock(0);
    clock.setBoot(BOOT);
    clock.calibrate([probe(1, 100)]);
    const before = clock.map(2_000_000);
    clock.observe(2_000_000, 500_000);
    expect(clock.map(2_000_000)).toBe(before);
    expect(before / 1000).toBeCloseTo(101, 3);
  });

  it('samples mapped in order stay in order across a calibration that steps back', () => {
    const clock = new DeviceClock(0);
    clock.setBoot(BOOT);
    clock.observe(1_000_000, 100_300); // A slow first packet: 300 ms late.
    const early = clock.map(1_000_000);
    clock.calibrate([probe(1.01, 100.01)]);
    const next = clock.map(1_010_000);
    expect(next).toBeGreaterThan(early);
    // The mapping itself says 100.01 s; the difference is counted into the uncertainty.
    expect(clock.snapshot(100_014).uncertaintyUs).toBeGreaterThan(250_000);
  });

  it('a new boot resets the mapping, and the replaced boot is refused from then on', () => {
    const clock = new DeviceClock(0);
    expect(clock.setBoot(null)).toBe(true);
    expect(clock.setBoot(BOOT)).toBe(true);
    clock.calibrate([probe(1, 100)]);
    expect(clock.setBoot(BOOT)).toBe(true);
    expect(clock.calibration).not.toBeNull();
    expect(clock.setBoot('00000000000000bb')).toBe(true);
    expect(clock.calibration).toBeNull();
    expect(clock.bootId).toBe('00000000000000bb');
    expect(clock.setBoot(BOOT)).toBe(false);
    expect(clock.bootId).toBe('00000000000000bb');
    // The counter keeps counting, so samples of different calibrations never share an id.
    expect(clock.calibrate([probe(1, 200, '00000000000000bb')]).calibrationId).toBe(2);
  });

  it('snapshot tells unsynced, syncing, synced and stale apart', () => {
    const clock = new DeviceClock(0);
    clock.setBoot(BOOT);
    expect(clock.snapshot(0)).toMatchObject({ state: 'unsynced', ageMs: null, uncertaintyUs: null, calibration: null });
    const sync = clock.calibrate([probe(1, 100)]);
    expect(clock.snapshot(100_004)).toMatchObject({ state: 'synced', ageMs: 0, bootId: BOOT });
    expect(clock.snapshot(100_004).uncertaintyUs).toBeCloseTo(sync.uncertaintyUs, 6);
    // The holdover allowance grows by 1000 ppm of the age: 1 us per ms.
    expect(clock.snapshot(130_004).uncertaintyUs).toBeCloseTo(sync.uncertaintyUs + 30_000, 6);
    expect(clock.snapshot(160_005).state).toBe('stale');
    clock.syncing = true;
    expect(clock.snapshot(100_004).state).toBe('syncing');
  });

  it('a failed calibration keeps the previous one', () => {
    const clock = new DeviceClock(0);
    clock.setBoot(BOOT);
    const sync = clock.calibrate([probe(1, 100)]);
    expect(() => clock.calibrate([])).toThrow(RingError);
    expect(() => clock.calibrate([probe(2, 101, '00000000000000cc')])).toThrow(/No valid four-timestamp probes/);
    expect(clock.calibration).toBe(sync);
    expect(clock.calibrationId).toBe(1);
  });
});
