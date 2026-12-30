// Device-to-host clock mapping: active calibration with a passive fallback.
//
// Device timestamps are microseconds on the ring's monotonic clock. Host
// times going in are `performance.now()` milliseconds; host times coming out
// are milliseconds on the `Date.now()` scale. Inside, the arithmetic is in
// seconds.
import { RingError } from './errors.js';
import type { ClockProbe, ClockSnapshot, ClockSync } from './types.js';

const MAX_POINTS = 30;
/** One tick of the ring's 32768 Hz clock, twice: the resolution allowance of a probe. */
const TICK_ALLOWANCE_S = 2 / 32768;

function push<T>(list: T[], item: T): void {
  list.push(item);
  if (list.length > MAX_POINTS) list.shift();
}

/** Drift regression with bounded slew; IMU and touch share one time axis. */
export class DeviceClock {
  /** Wall clock minus monotonic clock, milliseconds; fixed at creation to survive wall-clock steps. */
  readonly wallDeltaMs: number;
  /** Boot the mapping belongs to, or null before one is known. */
  bootId: string | null = null;
  /** Counts calibrations; 0 before the first one. */
  calibrationId = 0;
  /** The current calibration, or null while the mapping is passive. */
  calibration: ClockSync | null = null;
  /** Set by the session while a calibration is running. */
  syncing = false;
  /** Why the last calibration attempt failed, or null. */
  error: string | null = null;

  private readonly wallDelta: number;
  private slope = 1;
  private offset: number | null = null;
  private points: [number, number][] = [];
  private window: number | null = null;
  private lowest: [number, number] | null = null;
  private lastDev: number | null = null;
  private lastHost = 0;
  private activePoints: [number, number, number][] = [];
  private readonly retiredBoots = new Set<string>();
  private monotonicCorrectionUs = 0;

  /**
   * `wallDeltaMs` is the wall clock minus the monotonic clock, in
   * milliseconds; left out, it is measured now. Pass 0 to get host times on
   * the `performance.now()` scale.
   */
  constructor(wallDeltaMs: number = Date.now() - performance.now()) {
    this.wallDeltaMs = wallDeltaMs;
    this.wallDelta = this.wallDeltaMs / 1000;
  }

  /** Reset the offset, keep the learned drift. */
  reset(): void {
    this.offset = this.window = this.lowest = this.lastDev = null;
    this.lastHost = 0;
    this.points = [];
    this.activePoints = [];
    this.calibration = null;
    this.monotonicCorrectionUs = 0;
  }

  /**
   * Reset only for a new boot. Returns false for a boot that was already
   * replaced: its delayed packets must be dropped.
   */
  setBoot(bootId: string | null): boolean {
    if (!bootId || bootId === this.bootId) return true;
    if (this.retiredBoots.has(bootId)) return false;
    if (this.bootId) this.retiredBoots.add(this.bootId);
    this.reset();
    this.slope = 1;
    this.bootId = bootId;
    this.error = null;
    return true;
  }

  /** The calibration and its current quality estimate. */
  snapshot(nowMs: number = performance.now()): ClockSnapshot {
    const calibration = this.calibration;
    const ageMs = calibration ? Math.max(0, nowMs - calibration.calibratedAtMs) : null;
    const state = ageMs === null ? 'unsynced' : ageMs > 60_000 ? 'stale' : 'synced';
    return {
      state: this.syncing ? 'syncing' : state,
      bootId: this.bootId,
      ageMs,
      error: this.error,
      calibration,
      // Conservative holdover allowance (1000 ppm), not a hardware specification.
      uncertaintyUs:
        calibration && ageMs !== null ? calibration.uncertaintyUs + ageMs + this.monotonicCorrectionUs : null,
    };
  }

  /**
   * Select the probe with the least network delay, then fit drift across
   * spaced calibrations.
   *
   * The device's send time is taken just before the reply is queued by the
   * application, not when the radio transmits it.
   */
  calibrate(probes: readonly ClockProbe[]): ClockSync {
    const valid: { delay: number; probe: ClockProbe }[] = [];
    for (const probe of probes) {
      const h0 = probe.hostSentMs / 1000;
      const h1 = probe.hostReceivedMs / 1000;
      if (probe.bootId !== this.bootId || probe.devSentUs < probe.devReceivedUs || h1 < h0) continue;
      const delay = h1 - h0 - (this.slope * (probe.devSentUs - probe.devReceivedUs)) / 1e6;
      if (delay < -TICK_ALLOWANCE_S || delay > 2) continue;
      valid.push({ delay: Math.max(0, delay), probe });
    }
    let best = valid[0];
    if (!best) throw new RingError('No valid four-timestamp probes for the current boot');
    for (const candidate of valid) if (candidate.delay < best.delay) best = candidate;
    const delay = best.delay;
    const x = (best.probe.devReceivedUs + best.probe.devSentUs) / 2e6;
    const y = (best.probe.hostSentMs + best.probe.hostReceivedMs) / 2000;
    // Manual bursts must not overweight one instant in the long-term drift fit.
    const last = this.activePoints[this.activePoints.length - 1];
    if (!last || x - last[0] >= 10) push(this.activePoints, [x, y, delay]);
    let driftPpm: number | null = null;
    let residual = 0;
    const first = this.activePoints[0];
    if (first && this.activePoints.length >= 3 && x - first[0] >= 60) {
      const weights = this.activePoints.map((p) => 1 / Math.max(p[2], 0.001) ** 2);
      const total = weights.reduce((sum, w) => sum + w, 0);
      const xm = this.activePoints.reduce((sum, p, i) => sum + weights[i]! * p[0], 0) / total;
      const ym = this.activePoints.reduce((sum, p, i) => sum + weights[i]! * p[1], 0) / total;
      const den = this.activePoints.reduce((sum, p, i) => sum + weights[i]! * (p[0] - xm) ** 2, 0);
      const slope = this.activePoints.reduce((sum, p, i) => sum + weights[i]! * (p[0] - xm) * (p[1] - ym), 0) / den;
      this.slope = Math.max(0.999, Math.min(1.001, slope));
      driftPpm = (this.slope - 1) * 1e6;
      residual = Math.max(...this.activePoints.map((p) => Math.abs(p[1] - (y + this.slope * (p[0] - x)))));
    }
    this.offset = y - this.slope * x;
    this.calibrationId += 1;
    this.calibration = {
      offsetUs: (x - y) * 1e6,
      rttUs: delay * 1e6,
      method: 'four_timestamp',
      bootId: this.bootId,
      calibrationId: this.calibrationId,
      slope: this.slope,
      interceptMs: this.offset * 1000,
      wallDeltaMs: this.wallDeltaMs,
      calibratedAtMs: Math.max(...valid.map((v) => v.probe.hostReceivedMs)),
      uncertaintyUs: (delay / 2 + TICK_ALLOWANCE_S + residual) * 1e6,
      driftPpm,
      probes: valid.map((v) => ({ ...v.probe, selected: v === best })),
    };
    this.error = null;
    return this.calibration;
  }

  /** Passive synchronization from a device time and the host time of its arrival. */
  observe(tDevUs: number, arrivalMs: number): void {
    if (this.calibration) return; // Arrival queuing must never pull an actively calibrated clock.
    const dev = tDevUs / 1e6;
    const arrival = arrivalMs / 1000;
    if (this.offset === null) this.offset = arrival - this.slope * dev;
    // A sample cannot be acquired after its notification arrived. A slow
    // first connection event can bias the cold-start offset by hundreds of
    // milliseconds; enforce this upper bound at once, then slew ordinary
    // updates.
    this.offset = Math.min(this.offset, arrival - this.slope * dev);
    if (this.window === null) this.window = arrival;
    const candidate: [number, number] = [dev, arrival];
    if (this.lowest === null || arrival - this.slope * dev < this.lowest[1] - this.slope * this.lowest[0]) {
      this.lowest = candidate;
    }
    if (arrival - this.window >= 2) {
      push(this.points, this.lowest);
      if (this.points.length >= 3) {
        const [x0, y0] = this.points[0]!;
        const xs = this.points.map((p) => p[0] - x0);
        const ys = this.points.map((p) => p[1] - y0);
        const xm = xs.reduce((sum, v) => sum + v, 0) / xs.length;
        const ym = ys.reduce((sum, v) => sum + v, 0) / ys.length;
        const den = xs.reduce((sum, v) => sum + (v - xm) ** 2, 0);
        if (den) {
          let slope = xs.reduce((sum, v, i) => sum + (v - xm) * (ys[i]! - ym), 0) / den;
          slope = Math.min(1.001, Math.max(0.999, slope));
          const next = this.slope * 0.8 + slope * 0.2;
          this.offset += (this.slope - next) * dev;
          this.slope = next;
        }
      }
      const target = this.lowest[1] - this.slope * this.lowest[0];
      this.offset += Math.max(-0.0005, Math.min(0.0005, target - this.offset));
      this.window = arrival;
      this.lowest = candidate;
    }
  }

  /**
   * Map a device time to host time, milliseconds on the `Date.now()` scale.
   * Samples mapped in order stay in order.
   */
  map(tDevUs: number): number {
    if (this.offset === null) this.observe(tDevUs, performance.now());
    const raw = (this.slope * tDevUs) / 1e6 + (this.offset ?? 0) + this.wallDelta;
    let host = raw;
    if (this.lastDev !== null && tDevUs >= this.lastDev) {
      host = Math.max(host, this.lastHost + (tDevUs > this.lastDev ? 1e-6 : 0));
    }
    if (this.lastDev === null || tDevUs >= this.lastDev) {
      this.lastDev = tDevUs;
      this.lastHost = host;
      this.monotonicCorrectionUs = Math.max(0, (host - raw) * 1e6);
    }
    return host * 1000;
  }
}
