// RingSession against the simulated ring: handshake, commands, validation,
// streaming, orientation, clock calibration, power and reconnection.
import { create, toBinary } from '@bufbuild/protobuf';
import { afterEach, describe, expect, it, vi } from 'vitest';

import * as pb from '../src/gen/synoring_pb.js';
import {
  AckStatus,
  PowerAction,
  ProtocolMismatch,
  RingBusy,
  RingCommandError,
  RingDisconnected,
  RingError,
  RingIdentityChanged,
  RingNotFound,
  RingSession,
  RingTimeoutError,
  StreamProfile,
  Unsupported,
  type ClockSync,
  type ImuBatch,
  type ReconnectPolicy,
  type SessionOptions,
  type TouchFrame,
} from '../src/index.js';
import { SimulatedRing, type SimulatedRingOptions } from '../src/sim/simulated-ring.js';

const FAST: ReconnectPolicy = { initialBackoffMs: 5, maxBackoffMs: 20, maxAttempts: null };
// Automatic clock calibration sends commands of its own; the tests that count commands run without it.
const QUIET: SessionOptions = { reconnect: FAST, clockSync: false };
const TOUCH = { enterThreshold: 200, holdThreshold: 150, noiseFloor: 30, releaseMs: 60, sensitivity: 2 };
const NO_OFFSETS = [0, 0, 0, 0, 0, 0];
const UNIT_GAINS = [100, 100, 100, 100, 100, 100];
/** A ring from before protocol 0.1.1. */
const PROTO_0_1_0 = { protoVersion: 100 };

const sessions: RingSession[] = [];

afterEach(async () => {
  vi.useRealTimers();
  for (const session of sessions.splice(0)) await session.close();
});

function make(ringOptions: SimulatedRingOptions = {}, options: SessionOptions = QUIET) {
  const ring = new SimulatedRing(ringOptions);
  const warnings: string[] = [];
  const session = new RingSession(ring, { onWarning: (m) => warnings.push(m), ...options });
  sessions.push(session);
  const events: string[] = [];
  session.on('connection', (e) => {
    if (e.type === 'connected') events.push('connected');
    else if (e.type === 'disconnected') events.push(`disconnected:${e.reason}`);
    else if (e.type === 'reconnecting') events.push(`reconnecting:${e.attempt}`);
    else events.push(`failed:${e.error.name}`);
  });
  return { ring, session, events, warnings };
}

async function opened(ringOptions?: SimulatedRingOptions, options?: SessionOptions) {
  const made = make(ringOptions, options);
  await made.session.open();
  return made;
}

async function waitFor(check: () => boolean, what: string, timeoutMs = 2000): Promise<void> {
  const start = Date.now();
  while (!check()) {
    if (Date.now() - start > timeoutMs) throw new Error(`Timed out waiting for ${what}`);
    await new Promise((resolve) => setTimeout(resolve, 2));
  }
}

const pause = (ms: number): Promise<void> => new Promise((resolve) => setTimeout(resolve, ms));
const cases = (ring: SimulatedRing): (string | undefined)[] => ring.received.map((c) => c.cmd.case);
const profiles = (ring: SimulatedRing): number[] =>
  ring.received.flatMap((c) => (c.cmd.case === 'setStreamProfile' ? [c.cmd.value.profile as number] : []));
const caught = (promise: Promise<unknown>): Promise<unknown> => promise.then(() => undefined, (e: unknown) => e);

describe('handshake', () => {
  it('reads identity and status, then reports connected', async () => {
    const { session, events } = await opened({ serial: 'ABC123', name: 'Left hand', batteryPct: 64 });
    expect(session.isConnected).toBe(true);
    expect(session.info).toMatchObject({
      serial: 'ABC123',
      name: 'Left hand',
      protoVersion: 101,
      protocol: '0.1.1',
      address: 'sim:ABC123',
    });
    expect(session.status?.battery.percent).toBe(64);
    expect(session.status?.profile).toBe(StreamProfile.IDLE);
    expect(events).toEqual(['connected']);
  });

  it('accepts every 0.1.x ring', async () => {
    for (const protoVersion of [100, 101, 150, 199]) {
      const { session } = await opened({ protoVersion });
      expect(session.info?.protoVersion).toBe(protoVersion);
    }
  });

  it('refuses an older protocol and says the firmware is behind', async () => {
    const { session, events } = make({ protoVersion: 99 });
    const error = await caught(session.open());
    expect(error).toBeInstanceOf(ProtocolMismatch);
    expect(error).toMatchObject({ device: '0.0.99', supported: '0.1.x', upgrade: 'firmware' });
    expect(session.isConnected).toBe(false);
    expect(events).toEqual([]);
  });

  it('refuses a newer protocol and says the SDK is behind', async () => {
    const { ring, session } = make({ protoVersion: 200 });
    const error = await caught(session.open());
    expect(error).toMatchObject({ name: 'ProtocolMismatch', device: '0.2.0', upgrade: 'sdk' });
    expect((error as Error).message).toContain('update the SDK');
    // Nothing was sent to a ring this SDK does not understand.
    expect(ring.received).toHaveLength(0);
  });

  it('reports a ring that does not answer', async () => {
    const { ring, session } = make();
    ring.unreachable = true;
    await expect(session.open()).rejects.toBeInstanceOf(RingNotFound);
  });

  it('refuses another ring than the one asked for by serial', async () => {
    const { session } = make({ serial: 'OTHER' }, { ...QUIET, serial: 'MINE' });
    await expect(session.open()).rejects.toBeInstanceOf(RingIdentityChanged);
    expect(session.isConnected).toBe(false);
    const right = await opened({ serial: 'MINE' }, { ...QUIET, serial: 'MINE' });
    expect(right.session.info?.serial).toBe('MINE');
  });

  it('cannot be opened twice', async () => {
    const { session } = await opened();
    await expect(session.open()).rejects.toBeInstanceOf(RingError);
  });
});

describe('commands', () => {
  it('resolve on acknowledgement and number requests from 1', async () => {
    const { ring, session } = await opened();
    await session.setName('左手');
    await session.setName('右手');
    expect(ring.name).toBe('右手');
    expect(session.info?.name).toBe('右手');
    expect(ring.received.map((c) => c.reqId)).toEqual([1, 2]);
  });

  it('surface the status and detail of a rejection', async () => {
    const { session } = await opened(); // On battery: the ring refuses ship mode.
    const error = await caught(session.ship({ confirm: true }));
    expect(error).toBeInstanceOf(RingCommandError);
    expect(error).toMatchObject({ status: AckStatus.UNSUPPORTED, detail: 'charger required' });
  });

  it('wait the latency-aware time on a slow link, then time out', async () => {
    const { ring, session } = await opened();
    // The idle link (45 ms, 30 skipped events) fits in the default two seconds.
    expect(session.status?.link).toMatchObject({ connIntervalMs: 45, latency: 30 });
    expect(session.linkTimeoutMs(2000)).toBe(2000);
    // 400 ms interval, latency 4 -> (4 + 3) * 400 + 500.
    await session.setProfile({ batchSize: 2, ciMin: 320, ciMax: 320, latency: 4, phy: 2, onTxFull: 0, bufferMs: 0, motionGateDps: 0 });
    expect(session.linkTimeoutMs(2000)).toBe(3300);
    expect(session.linkTimeoutMs(8000)).toBe(8000);
    vi.useFakeTimers();
    ring.silent = true;
    let settled = false;
    const result = caught(session.setName('x'));
    void result.then(() => (settled = true));
    await vi.advanceTimersByTimeAsync(3200);
    expect(settled).toBe(false);
    await vi.advanceTimersByTimeAsync(150);
    const error = await result;
    expect(error).toBeInstanceOf(RingTimeoutError);
    // The ring took the write and said nothing: the error tells that apart from a write that never got through.
    expect((error as RingTimeoutError).stage).toBe('reply');
    expect((error as RingTimeoutError).message).toContain('link 400 ms, latency 4');
  });

  it('say so when the link never confirmed the write', async () => {
    const { ring, session } = await opened();
    vi.useFakeTimers();
    ring.write = () => new Promise<void>(() => {});
    const result = caught(session.setName('x'));
    await vi.advanceTimersByTimeAsync(2100);
    const error = await result;
    expect(error).toBeInstanceOf(RingTimeoutError);
    expect((error as RingTimeoutError).stage).toBe('write');
  });

  it('are refused while the ring is not connected', async () => {
    const { session } = make();
    await expect(session.setName('x')).rejects.toBeInstanceOf(RingDisconnected);
  });

  it('pushed status updates reach listeners', async () => {
    const { ring, session } = await opened();
    const seen: boolean[] = [];
    session.on('status', (s) => seen.push(s.streaming));
    await session.setName('abc');
    await waitFor(() => seen.length > 0, 'a status notification');
    expect(ring.received).toHaveLength(1);
  });

  it('refreshStatus reads the ring again', async () => {
    const { ring, session } = await opened({ batteryPct: 50 });
    ring.batteryPct = 0; // No estimate.
    ring.charging = true;
    const status = await session.refreshStatus();
    expect(status.battery).toMatchObject({ percent: null, charging: true, vinPresent: true });
    expect(session.status).toBe(status);
  });
});

describe('validation happens before anything is sent', () => {
  it('IMU configuration outside the ring capabilities', async () => {
    const { ring, session } = await opened();
    await expect(session.setImuConfig({ odrHz: 999, accelFsG: 4, gyroFsDps: 2000, batchSize: 2 })).rejects.toThrow(RangeError);
    await expect(session.setImuConfig({ odrHz: 240, accelFsG: 4, gyroFsDps: 2000, batchSize: 13 })).rejects.toThrow(RangeError);
    await expect(session.setImuConfig({ odrHz: 240, accelFsG: 3, gyroFsDps: 2000, batchSize: 2 })).rejects.toThrow(RangeError);
    expect(ring.received).toHaveLength(0);
  });

  it('touch thresholds must be ordered', async () => {
    const { ring, session } = await opened();
    await expect(session.setTouchConfig({ ...TOUCH, holdThreshold: 200 })).rejects.toThrow(RangeError);
    await expect(session.setTouchConfig({ ...TOUCH, sensitivity: 4 })).rejects.toThrow(RangeError);
    await expect(session.setTouchConfig({ ...TOUCH, releaseMs: 251 })).rejects.toThrow(RangeError);
    await expect(session.setTouchConfig({ ...TOUCH, noiseFloor: 1.5 })).rejects.toThrow(RangeError);
    expect(ring.received).toHaveLength(0);
  });

  it('power policy needs a wake source and a sane timeout', async () => {
    const { ring, session } = await opened();
    const policy = { idleTimeoutS: 600, wakeOnTouch: true, wakeOnMotion: true, lowBatteryStandby: true };
    await expect(session.setPowerPolicy({ ...policy, wakeOnTouch: false, wakeOnMotion: false })).rejects.toThrow(RangeError);
    await expect(session.setPowerPolicy({ ...policy, idleTimeoutS: 604_801 })).rejects.toThrow(RangeError);
    expect(ring.received).toHaveLength(0);
    await session.setPowerPolicy({ ...policy, idleTimeoutS: 1800, wakeOnMotion: false });
    expect(ring.powerPolicy).toEqual({ ...policy, idleTimeoutS: 1800, wakeOnMotion: false });
  });

  it('device name is 1 to 26 bytes of printable UTF-8', async () => {
    const { ring, session } = await opened();
    await expect(session.setName('')).rejects.toThrow(RangeError);
    await expect(session.setName('a'.repeat(27))).rejects.toThrow(RangeError);
    await expect(session.setName('戒'.repeat(9))).rejects.toThrow(RangeError); // 27 bytes
    await expect(session.setName('tab\there')).rejects.toThrow(RangeError);
    expect(ring.received).toHaveLength(0);
    await session.setName('戒'.repeat(8)); // 24 bytes
    await session.setName('My Ring 2');
    expect(ring.name).toBe('My Ring 2');
  });

  it('custom profile limits', async () => {
    const { ring, session } = await opened();
    const custom = { batchSize: 2, ciMin: 6, ciMax: 12, latency: 0, phy: 2, onTxFull: 0, bufferMs: 0, motionGateDps: 0 };
    await expect(session.setProfile({ ...custom, ciMin: 5 })).rejects.toThrow(RangeError);
    await expect(session.setProfile({ ...custom, phy: 3 })).rejects.toThrow(RangeError);
    // Supervision budget: ciMax * (latency + 1) * 2500 must stay under 6 000 000.
    await expect(session.setProfile({ ...custom, ciMax: 800, latency: 2 })).rejects.toThrow(RangeError);
    await expect(session.setProfile('turbo' as 'idle')).rejects.toThrow(RangeError);
    expect(ring.received).toHaveLength(0);
    expect(await session.setProfile({ ...custom, ciMax: 40, latency: 1, phy: 1 })).toEqual({
      connIntervalMs: 50,
      latency: 1,
      phy: 1,
    });
    expect(session.status?.profile).toBe(StreamProfile.CUSTOM);
  });

  it('standby, ship mode and reboot need explicit confirmation', async () => {
    const { ring, session } = await opened({ charging: true });
    const unconfirmed = {} as { confirm: true };
    await expect(session.standby(unconfirmed)).rejects.toBeInstanceOf(RingError);
    await expect(session.ship(unconfirmed)).rejects.toBeInstanceOf(RingError);
    await expect(session.reboot(unconfirmed)).rejects.toThrow(/requires \{ confirm: true \}/);
    await expect((session.standby as () => Promise<void>)()).rejects.toBeInstanceOf(RingError);
    expect(ring.received).toHaveLength(0);
  });
});

describe('settings', () => {
  it('touch configuration is applied and read back', async () => {
    const { ring, session } = await opened();
    const applied = { ...TOUCH, electrodeSensitivityOffset: NO_OFFSETS, electrodeGainPct: UNIT_GAINS };
    expect(await session.setTouchConfig(TOUCH)).toEqual(applied);
    expect(session.status?.touchConfig).toEqual(applied);
    expect(ring.touchConfig).toEqual(applied);
  });

  it('a readback that differs from the request is an error', async () => {
    const { ring, session } = await opened();
    // A ring that acknowledges and then reports another threshold than it was given.
    const reported = Object.getOwnPropertyDescriptor(SimulatedRing.prototype, 'touchConfig')!.get!;
    Object.defineProperty(ring, 'touchConfig', {
      get: () => ({ ...(reported.call(ring) as object), enterThreshold: 181 }),
    });
    const error = await caught(session.setTouchConfig(TOUCH));
    expect(error).toBeInstanceOf(RingCommandError);
    expect(error).toMatchObject({ status: AckStatus.INVALID, detail: 'Touch configuration readback differs from the request' });
  });

  it('profile change returns the negotiated link and updates status', async () => {
    const { session } = await opened();
    expect(await session.setProfile('realtime')).toEqual({ connIntervalMs: 15, latency: 0, phy: 2 });
    expect(session.status?.profile).toBe(StreamProfile.REALTIME);
    expect(session.linkTimeoutMs(2000)).toBe(2000);
  });

  it('profile changes wait for ProfileApplied, which follows the acknowledgement', async () => {
    const { ring, session } = await opened({ profileAppliedDelayMs: 15 });
    let done = false;
    const change = session.setProfile('record').then((link) => {
      done = true;
      return link;
    });
    await pause(5);
    expect(ring.received).toHaveLength(1);
    expect(done).toBe(false);
    expect(await change).toEqual({ connIntervalMs: 30, latency: 0, phy: 2 });
  });

  it('profile changes go out one at a time, so the ring never answers busy', async () => {
    const { ring, session } = await opened({ profileAppliedDelayMs: 10 });
    const links = await Promise.all([session.setProfile('realtime'), session.setProfile('record'), session.setProfile('idle')]);
    expect(links.map((link) => link.connIntervalMs)).toEqual([15, 30, 45]);
    expect(profiles(ring)).toEqual([StreamProfile.REALTIME, StreamProfile.RECORD, StreamProfile.IDLE]);
    expect(session.status?.profile).toBe(StreamProfile.IDLE);
    // The ring itself refuses a change while one is pending; a failed change does not block the next.
    ring.failNext = AckStatus.BUSY;
    await expect(session.setProfile('realtime')).rejects.toMatchObject({ status: AckStatus.BUSY });
    await session.setProfile('realtime');
  });

  it('a notification rate most hosts cannot take is reported as a warning', async () => {
    const { session, warnings } = await opened();
    await session.setImuConfig({ odrHz: 960, accelFsG: 4, gyroFsDps: 2000, batchSize: 2 });
    expect(warnings).toHaveLength(1);
    expect(warnings[0]).toContain('200/s');
    expect(session.status?.imuConfig).toEqual({ odrHz: 960, accelFsG: 4, gyroFsDps: 2000, batchSize: 2, orientation: false });
  });
});

describe('IMU stream', () => {
  it('starts in the SDK order and delivers scaled samples', async () => {
    const { ring, session } = await opened();
    const batches: ImuBatch[] = [];
    session.on('imu', (b) => batches.push(b));
    await session.startImuStream('realtime');
    expect(cases(ring)).toEqual(['setStreamProfile', 'setImuConfig', 'startStream']);
    await waitFor(() => batches.length >= 2, 'two IMU batches');
    expect(batches[0]!.streamBoundary).toBe(true);
    expect(batches[1]!.streamBoundary).toBe(false);
    expect(batches[0]!.samples).toHaveLength(2);
    expect(batches[0]!.seq).toBe(0);
    expect(batches[1]!.seq).toBe(1);
    const sample = batches[0]!.samples[0]!;
    expect(Math.hypot(...sample.accelG)).toBeCloseTo(1, 2);
    expect(sample.accelG[2]).toBeGreaterThan(0.99);
    expect(sample.orientation).toBeNull();
    expect(sample.qvarMv).toBeNull();
    // Host times are on the Date.now() scale and follow the device clock.
    expect(Math.abs(sample.tHostMs - Date.now())).toBeLessThan(2000);
    const second = batches[0]!.samples[1]!;
    expect(second.tDevUs - sample.tDevUs).toBe(4167);
    expect(second.tHostMs - sample.tHostMs).toBeCloseTo(4.167, 2);
    expect(batches[0]!.bootId).toBe(session.info!.bootId);

    await session.stopImuStream();
    expect(cases(ring).slice(3)).toEqual(['stopStream', 'setStreamProfile']);
    expect(profiles(ring).at(-1)).toBe(StreamProfile.IDLE);
    const count = batches.length;
    await pause(30);
    expect(batches.length).toBe(count);
  });

  it('carries Qvar in millivolts from a ring that has the electrode, and nothing from one that has not', async () => {
    const wired = await opened({ qvar: true });
    const batches: ImuBatch[] = [];
    wired.session.on('imu', (b) => batches.push(b));
    await wired.session.startImuStream('realtime');
    await waitFor(() => batches.length >= 20, 'twenty IMU batches');
    expect(wired.session.info!.capabilities.qvar).toBe(true);
    const values = batches.flatMap((b) => b.samples.map((s) => s.qvarMv!));
    // The simulated electrode: an offset near -38 mV under hum and movement of a few tens of millivolts.
    const mean = values.reduce((sum, v) => sum + v, 0) / values.length;
    expect(mean).toBeGreaterThan(-60);
    expect(mean).toBeLessThan(-15);
    // Whole counts of the sensor, 78 to the millivolt.
    expect(values[0]! * 78).toBeCloseTo(Math.round(values[0]! * 78), 6);
    await wired.session.close();

    // The electrode is there, but the ring speaks a protocol from before Qvar.
    const old = await opened({ ...PROTO_0_1_0, qvar: true });
    expect(old.session.info!.capabilities.qvar).toBe(false);
  });

  it('Qvar reads 0 above 240 Hz', async () => {
    const { session } = await opened({ qvar: true });
    const batches: ImuBatch[] = [];
    session.on('imu', (b) => batches.push(b));
    await session.startImuStream('record', { odrHz: 480 });
    await waitFor(() => batches.length >= 2, 'two IMU batches');
    expect(batches.flatMap((b) => b.samples.map((s) => s.qvarMv))).toSatisfy((all: number[]) => all.every((v) => v === 0));
  });

  it('record profile batches 12 samples', async () => {
    const { ring, session } = await opened();
    await session.startImuStream('record');
    const config = ring.received[1]!.cmd;
    expect(config.case === 'setImuConfig' && config.value.batchSize).toBe(12);
    expect(session.status?.imuConfig.batchSize).toBe(12);
  });

  it('individual sensor settings can be overridden at start', async () => {
    const { ring, session } = await opened();
    await session.startImuStream('realtime', { odrHz: 120, accelFsG: 8 });
    const config = ring.received[1]!.cmd;
    expect(config.case === 'setImuConfig' && config.value).toMatchObject({
      odrHz: 120,
      accelFsG: 8,
      gyroFsDps: 2000,
      batchSize: 2,
      orientation: false,
    });
  });

  it("stays on the stream's link while touch is still watched", async () => {
    const { ring, session } = await opened();
    await session.enableNotifications('touch');
    await session.startImuStream();
    await session.stopImuStream();
    expect(cases(ring).at(-1)).toBe('stopStream');
    expect(profiles(ring)).toEqual([StreamProfile.REALTIME]);
  });

  it('can stop without going idle, to restart soon', async () => {
    const { ring, session } = await opened();
    await session.startImuStream();
    await session.stopImuStream(false);
    expect(cases(ring).at(-1)).toBe('stopStream');
    await session.startImuStream('record');
    expect(session.status?.profile).toBe(StreamProfile.RECORD);
  });

  it('cannot be started twice', async () => {
    const { ring, session } = await opened();
    await session.startImuStream();
    const sent = ring.received.length;
    await expect(session.startImuStream()).rejects.toBeInstanceOf(RingBusy);
    expect(ring.received.length).toBe(sent);
  });

  it('a start the ring refuses leaves no stream behind', async () => {
    const { ring, session } = await opened();
    ring.failNext = AckStatus.BUSY;
    await expect(session.startImuStream()).rejects.toBeInstanceOf(RingCommandError);
    await session.startImuStream();
    expect(session.status?.profile).toBe(StreamProfile.REALTIME);
  });
});

describe('orientation', () => {
  it('adds a unit quaternion to every sample when asked for', async () => {
    const { ring, session } = await opened();
    expect(session.info?.capabilities).toMatchObject({ orientation: true, orientationMaxHz: 480 });
    const batches: ImuBatch[] = [];
    session.on('imu', (b) => batches.push(b));
    await session.startImuStream('realtime', { orientation: true });
    const config = ring.received[1]!.cmd;
    expect(config.case === 'setImuConfig' && config.value.orientation).toBe(true);
    expect(session.status?.imuConfig.orientation).toBe(true);
    await waitFor(() => batches.length >= 3, 'three IMU batches');
    const samples = batches.flatMap((b) => b.samples);
    // The first entry is the identity: the fusion block has not produced a value yet.
    expect(samples[0]!.orientation!.toArray()).toEqual([1, 0, 0, 0]);
    for (const sample of samples) {
      const q = sample.orientation!;
      expect(Math.hypot(q.w, q.x, q.y, q.z)).toBeCloseTo(1, 4);
    }
    // At rest the accelerometer reads gravity: rotated into the reference frame it points up.
    const last = samples.at(-1)!;
    const up = last.orientation!.rotate(last.accelG);
    expect(up[0]).toBeCloseTo(0, 2);
    expect(up[1]).toBeCloseTo(0, 2);
    expect(up[2]).toBeCloseTo(1, 2);
  });

  it('a packet holds at most 9 samples with orientation', async () => {
    const { session } = await opened();
    const batches: ImuBatch[] = [];
    session.on('imu', (b) => batches.push(b));
    await session.startImuStream('record', { orientation: true });
    await waitFor(() => batches.length >= 1, 'an IMU batch');
    expect(batches[0]!.samples).toHaveLength(9);
    expect(batches[0]!.samples.every((s) => s.orientation !== null)).toBe(true);
  });

  it('is refused before anything is sent when the ring does not offer it', async () => {
    const { ring, session } = await opened({ orientation: false });
    expect(session.info?.capabilities).toMatchObject({ orientation: false, orientationMaxHz: 0 });
    await expect(session.startImuStream('realtime', { orientation: true })).rejects.toBeInstanceOf(Unsupported);
    await expect(
      session.setImuConfig({ odrHz: 240, accelFsG: 4, gyroFsDps: 2000, batchSize: 2, orientation: true }),
    ).rejects.toThrow(/does not provide orientation/);
    expect(ring.received).toHaveLength(0);
    // The stream itself still works.
    await session.startImuStream('realtime');
  });

  it('above its own rate the ring needs an even batch size', async () => {
    const { session } = await opened();
    const config = { odrHz: 960, accelFsG: 4, gyroFsDps: 2000, orientation: true };
    await expect(session.setImuConfig({ ...config, batchSize: 5 })).rejects.toMatchObject({ status: AckStatus.RANGE });
    await session.setImuConfig({ ...config, batchSize: 10 });
    expect(session.status?.imuConfig).toMatchObject({ odrHz: 960, batchSize: 10, orientation: true });
  });
});

describe('touch', () => {
  it('frames arrive once notifications are enabled', async () => {
    const { ring, session } = await opened();
    const frames: TouchFrame[] = [];
    session.on('touch', (f) => frames.push(f));
    ring.emitTouch(0.5);
    expect(frames).toHaveLength(0);
    await session.enableNotifications('touch');
    ring.emitTouch(0.437);
    ring.emitTouch(null);
    expect(frames.map((f) => f.active)).toEqual([true, false]);
    // The position is worked out from the six readings, as the ring does, so it lands near the finger.
    expect(frames[0]!.position).toBeCloseTo(0.437, 1);
    expect(frames[1]!.position).toBeNull();
    expect(frames[0]!.sensors).toHaveLength(6);
    await session.disableNotifications('touch');
    ring.emitTouch(0.5);
    expect(frames).toHaveLength(2);
  });
});

describe('clock calibration', () => {
  it('runs after the handshake without delaying open, and stamps later samples', async () => {
    const { ring, session } = make({ responseDelayMs: 2 }, { reconnect: FAST });
    const syncs: ClockSync[] = [];
    session.on('clockSync', (sync) => syncs.push(sync));
    await session.open();
    // Open has returned; the eight round trips are still under way.
    expect(session.clock.snapshot().state).toBe('syncing');
    expect(session.clock.calibration).toBeNull();
    await waitFor(() => syncs.length === 1, 'the calibration');
    expect(cases(ring)).toEqual(new Array(8).fill('getDeviceTime'));
    const sync = syncs[0]!;
    expect(sync).toMatchObject({ method: 'four_timestamp', calibrationId: 1, bootId: session.info!.bootId, slope: 1 });
    expect(sync.probes).toHaveLength(8);
    expect(sync.probes.filter((p) => p.selected)).toHaveLength(1);
    expect(sync.rttUs).toBeGreaterThan(0);
    expect(session.clock.snapshot()).toMatchObject({ state: 'synced', error: null });

    const batches: ImuBatch[] = [];
    session.on('imu', (b) => batches.push(b));
    await session.startImuStream();
    await waitFor(() => batches.length >= 1, 'an IMU batch');
    expect(batches[0]!.calibrationId).toBe(1);
    expect(Math.abs(batches[0]!.tHostMs - Date.now())).toBeLessThan(2000);
  });

  it('can be requested, and calls made meanwhile join the running one', async () => {
    const { ring, session } = await opened();
    expect(session.clock.snapshot().state).toBe('unsynced');
    const [first, second] = await Promise.all([session.syncClock(), session.syncClock()]);
    expect(second).toBe(first);
    expect(cases(ring)).toHaveLength(8);
    expect((await session.syncClock()).calibrationId).toBe(2);
  });

  it('samples before the first calibration carry id 0 and a time from their arrival', async () => {
    const { session } = await opened();
    const batches: ImuBatch[] = [];
    session.on('imu', (b) => batches.push(b));
    await session.startImuStream();
    await waitFor(() => batches.length >= 1, 'an IMU batch');
    expect(batches[0]!.calibrationId).toBe(0);
    // The newest sample of a batch cannot be later than the notification that carried it.
    const newest = batches[0]!.samples.at(-1)!;
    expect(newest.tHostMs - session.clock.wallDeltaMs).toBeLessThanOrEqual(batches[0]!.arrivalMs + 0.01);
  });

  it('a ring that does not answer leaves the session usable and the reason on record', async () => {
    vi.useFakeTimers();
    const { ring, session, warnings } = make({}, { reconnect: FAST });
    ring.silent = true;
    await session.open();
    expect(session.isConnected).toBe(true);
    await vi.advanceTimersByTimeAsync(2100);
    expect(session.clock.calibration).toBeNull();
    expect(session.clock.snapshot()).toMatchObject({ state: 'unsynced' });
    expect(session.clock.error).toContain('getDeviceTime');
    expect(warnings.some((w) => w.includes('Automatic clock calibration unavailable'))).toBe(true);
    vi.useRealTimers();
    ring.silent = false;
    await expect(session.syncClock()).resolves.toMatchObject({ calibrationId: 1 });
    expect(session.clock.error).toBeNull();
  });

  it('is renewed when it has grown older than 30 seconds', async () => {
    vi.useFakeTimers();
    const { ring, session } = make({}, { reconnect: FAST });
    await session.open();
    await vi.advanceTimersByTimeAsync(10);
    expect(session.clock.calibrationId).toBe(1);
    await vi.advanceTimersByTimeAsync(29_000);
    expect(session.clock.calibrationId).toBe(1);
    await vi.advanceTimersByTimeAsync(32_000);
    expect(session.clock.calibrationId).toBe(2);
    expect(cases(ring)).toHaveLength(16);
  });

  it('is taken again after a reboot, for the new boot', async () => {
    const { session } = await opened({}, { reconnect: FAST });
    await waitFor(() => session.clock.calibrationId === 1, 'the first calibration');
    const boot = session.info!.bootId;
    await session.reboot({ confirm: true });
    await waitFor(() => session.clock.calibrationId === 2, 'the calibration after the reboot');
    expect(session.clock.calibration!.bootId).toBe(session.info!.bootId);
    expect(session.clock.calibration!.bootId).not.toBe(boot);
  });
});

describe('robustness', () => {
  it('an undecodable packet is counted and does not end the session', async () => {
    const { ring, session, warnings } = await opened();
    ring.onPacket?.({ channel: 'status', data: new Uint8Array([0xff, 0xff, 0xff]), arrivalMs: 0 });
    expect(session.decodeErrors).toBe(1);
    expect(warnings).toHaveLength(1);
    await session.setName('still works');
  });

  it('a failing listener does not stop the others', async () => {
    const { ring, session } = await opened();
    await session.enableNotifications('touch');
    let reached = false;
    session.on('touch', () => {
      throw new Error('listener bug');
    });
    session.on('touch', () => (reached = true));
    ring.emitTouch(0.1);
    expect(reached).toBe(true);
  });

  it('a removed listener is not called again', async () => {
    const { ring, session } = await opened();
    await session.enableNotifications('touch');
    let count = 0;
    const off = session.on('touch', () => (count += 1));
    ring.emitTouch(0.1);
    off();
    ring.emitTouch(0.2);
    expect(count).toBe(1);
  });

  it('delayed packets of a boot that was replaced are dropped', async () => {
    const { ring, session } = await opened();
    const oldBootId = session.info!.bootId!;
    const oldBoot = BigInt(`0x${oldBootId}`);
    await session.reboot({ confirm: true });
    expect(session.status!.bootId).not.toBe(oldBootId);
    const current = session.status;
    const statuses: unknown[] = [];
    const batches: ImuBatch[] = [];
    const frames: TouchFrame[] = [];
    session.on('status', (s) => statuses.push(s));
    session.on('imu', (b) => batches.push(b));
    session.on('touch', (f) => frames.push(f));
    const arrivalMs = performance.now();
    ring.onPacket?.({
      channel: 'status',
      data: toBinary(pb.DeviceStatusSchema, create(pb.DeviceStatusSchema, { batteryPct: 3, bootId: oldBoot })),
      arrivalMs,
    });
    ring.onPacket?.({
      channel: 'imu',
      data: toBinary(pb.ImuBatchSchema, create(pb.ImuBatchSchema, { odrHz: 240, bootId: oldBoot, samples: [{}] })),
      arrivalMs,
    });
    ring.onPacket?.({
      channel: 'touch',
      data: toBinary(pb.TouchFrameSchema, create(pb.TouchFrameSchema, { active: true, position: 1, bootId: oldBoot })),
      arrivalMs,
    });
    expect([statuses, batches, frames]).toEqual([[], [], []]);
    expect(session.status).toBe(current);
    expect(session.decodeErrors).toBe(0);
  });
});

describe('reconnection', () => {
  it('fails the waiting command, then reconnects to the same ring', async () => {
    const { ring, session, events } = await opened();
    ring.silent = true;
    const waiting = caught(session.setName('lost'));
    await pause(5);
    ring.dropLink();
    expect(await waiting).toBeInstanceOf(RingDisconnected);
    ring.silent = false;
    await waitFor(() => events.at(-1) === 'connected' && events.length > 1, 'reconnection');
    expect(events).toEqual(['connected', 'disconnected:LINK_LOST', 'reconnecting:1', 'connected']);
    await session.setName('back');
    expect(ring.name).toBe('back');
  });

  it('restores a running stream and its notifications', async () => {
    const { ring, session, events } = await opened();
    const batches: ImuBatch[] = [];
    session.on('imu', (b) => batches.push(b));
    await session.startImuStream('record', { orientation: true, batchSize: 6 });
    await waitFor(() => batches.length >= 1, 'a batch before the drop');
    ring.received.length = 0;
    ring.dropLink();
    await waitFor(() => events.at(-1) === 'connected' && events.length > 1, 'reconnection');
    expect(cases(ring)).toEqual(['setStreamProfile', 'setImuConfig', 'startStream']);
    expect(profiles(ring)).toEqual([StreamProfile.RECORD]);
    const before = batches.length;
    await waitFor(() => batches.length > before, 'a batch after the drop');
    expect(batches[before]!.streamBoundary).toBe(true);
    expect(batches[before]!.samples).toHaveLength(6);
    expect(batches[before]!.samples[1]!.orientation).not.toBeNull();
  });

  it('restores touch notifications', async () => {
    const { ring, session, events } = await opened();
    const frames: TouchFrame[] = [];
    session.on('touch', (f) => frames.push(f));
    await session.enableNotifications('touch');
    ring.dropLink();
    await waitFor(() => events.at(-1) === 'connected' && events.length > 1, 'reconnection');
    ring.emitTouch(0.3);
    expect(frames.at(-1)?.active).toBe(true);
  });

  it('backs off exponentially up to the cap and gives up after maxAttempts', async () => {
    const { ring, session, events } = await opened({}, {
      ...QUIET,
      reconnect: { initialBackoffMs: 100, maxBackoffMs: 300, maxAttempts: 4 },
    });
    vi.useFakeTimers();
    const start = Date.now();
    const at: number[] = [];
    session.on('connection', (e) => {
      if (e.type !== 'connected') at.push(Date.now() - start);
    });
    ring.dropLink();
    ring.unreachable = true;
    await vi.advanceTimersByTimeAsync(2000);
    expect(events).toEqual([
      'connected',
      'disconnected:LINK_LOST',
      'reconnecting:1',
      'reconnecting:2',
      'reconnecting:3',
      'reconnecting:4',
      'failed:RingDisconnected',
    ]);
    // Waits of 100, 200, 300 (capped from 400) and 300 ms.
    expect(at.slice(1)).toEqual([0, 100, 300, 600, 900]);
  });

  it('keeps trying until the ring answers again', async () => {
    const { ring, events } = await opened();
    ring.dropLink();
    ring.unreachable = true;
    await waitFor(() => events.includes('reconnecting:3'), 'three attempts');
    ring.unreachable = false;
    await waitFor(() => events.at(-1) === 'connected', 'reconnection');
  });

  it('stops for good when a different ring answers', async () => {
    const { ring, session, events } = await opened({ serial: 'MINE' });
    ring.dropLink();
    ring.serial = 'OTHER';
    await waitFor(() => events.some((e) => e.startsWith('failed')), 'the failure');
    await pause(60);
    expect(events).toEqual(['connected', 'disconnected:LINK_LOST', 'reconnecting:1', 'failed:RingIdentityChanged']);
    expect(session.isConnected).toBe(false);
  });

  it('stops for good when the ring comes back with a protocol this SDK does not speak', async () => {
    const { ring, events } = await opened();
    ring.dropLink();
    ring.protoVersion = 200;
    await waitFor(() => events.some((e) => e.startsWith('failed')), 'the failure');
    expect(events.at(-1)).toBe('failed:ProtocolMismatch');
  });

  it('does not reconnect when disabled', async () => {
    const { ring, events } = await opened({}, { ...QUIET, reconnect: null });
    ring.dropLink();
    await pause(40);
    expect(events).toEqual(['connected', 'disconnected:LINK_LOST']);
  });
});

describe('power', () => {
  it('standby is a deliberate disconnect: no reconnection', async () => {
    const { ring, session, events } = await opened();
    await session.standby({ confirm: true });
    await waitFor(() => events.length > 1, 'the disconnect');
    await pause(60);
    expect(events).toEqual(['connected', 'disconnected:STANDBY']);
    const sent = ring.received.at(-1)!.cmd;
    expect(sent.case === 'power' && sent.value.action).toBe(PowerAction.STANDBY);
  });

  it('ship mode on a charger disconnects with its own reason', async () => {
    const { session, events } = await opened({ charging: true });
    await session.ship({ confirm: true });
    await waitFor(() => events.length > 1, 'the disconnect');
    expect(events).toEqual(['connected', 'disconnected:SHIP']);
  });

  it('soft reboot waits for the same ring in a new boot', async () => {
    const { session, events } = await opened();
    const boot = session.info?.bootId;
    expect(await session.reboot({ confirm: true })).toBe('soft');
    expect(session.isConnected).toBe(true);
    expect(session.info?.bootId).not.toBe(boot);
    expect(session.status?.power).toEqual({ wakeReason: 'RESET', lastOffReason: 'REBOOT_SOFT' });
    expect(events).toEqual(['connected', 'disconnected:LINK_LOST', 'reconnecting:1', 'connected']);
  });

  it('hard reboot on battery falls back to soft when the ring cannot do it', async () => {
    const { ring, session, warnings } = await opened();
    expect(await session.reboot({ confirm: true, hard: true })).toBe('soft');
    const sent = ring.received.at(-1)!.cmd;
    expect(sent.case === 'power' && sent.value.action).toBe(PowerAction.REBOOT_SOFT);
    expect(warnings).toContain('Hard reset unavailable on battery; using soft reboot.');
  });

  it('hard reboot on a charger is sent as hard, and retried soft if refused', async () => {
    const charging = await opened({ charging: true });
    expect(await charging.session.reboot({ confirm: true, hard: true })).toBe('hard');

    const refused = await opened({ charging: true });
    refused.ring.failNext = AckStatus.UNSUPPORTED;
    expect(await refused.session.reboot({ confirm: true, hard: true })).toBe('soft');
    expect(refused.ring.received.map((c) => c.cmd.case === 'power' && c.cmd.value.action)).toEqual([
      PowerAction.REBOOT_HARD,
      PowerAction.REBOOT_SOFT,
    ]);
  });

  it('reboot reconnects even when automatic reconnection is off', async () => {
    const { session } = await opened({}, { ...QUIET, reconnect: null });
    expect(await session.reboot({ confirm: true })).toBe('soft');
    expect(session.isConnected).toBe(true);
  });

  it('a reboot puts the stream settings back to the defaults and keeps the stored ones', async () => {
    const { ring, session } = await opened();
    await session.setTouchConfig(TOUCH);
    await session.setImuConfig({ odrHz: 480, accelFsG: 8, gyroFsDps: 500, batchSize: 8 });
    await session.setProfile('record');
    await session.reboot({ confirm: true });
    expect(session.status).toMatchObject({
      profile: StreamProfile.IDLE,
      imuConfig: { odrHz: 240, accelFsG: 4, gyroFsDps: 2000, batchSize: 2, orientation: false },
      touchConfig: TOUCH,
    });
    expect(ring.touchConfig).toMatchObject(TOUCH);
  });
});

describe('close', () => {
  it('stops the stream, reports CLOSED and refuses further commands', async () => {
    const { ring, session, events } = await opened();
    await session.startImuStream();
    await session.close();
    expect(cases(ring)).toContain('stopStream');
    expect(events).toEqual(['connected', 'disconnected:CLOSED']);
    await expect(session.setName('x')).rejects.toBeInstanceOf(RingDisconnected);
    ring.dropLink();
    await pause(30);
    expect(events).toHaveLength(2);
  });

  it('ends the automatic clock calibration', async () => {
    vi.useFakeTimers();
    const { ring, session } = make({}, { reconnect: FAST });
    await session.open();
    await vi.advanceTimersByTimeAsync(10);
    await session.close();
    const sent = ring.received.length;
    await vi.advanceTimersByTimeAsync(120_000);
    expect(ring.received.length).toBe(sent);
  });
});

describe('the touch strip', () => {
  const frame = async (session: RingSession): Promise<TouchFrame> =>
    new Promise((resolve) => {
      const off = session.on('touch', (f) => {
        off();
        resolve(f);
      });
    });

  it('reports idle readings by itself once touch is subscribed', async () => {
    const { session } = await opened({ touch: { drift: [4, 0, 7, 0, 0, 2] } });
    await session.enableNotifications('touch');
    const idle = await frame(session);
    expect(idle).toMatchObject({ active: false, position: null, sensors: [4, 0, 7, 0, 0, 2] });
  });

  it('reads stronger at a higher gain and stops at 255', async () => {
    const { ring, session } = await opened({ touch: { signal: 100 } });
    await session.enableNotifications('touch');
    ring.touchAt(0.4);
    expect((await frame(session)).sensors[2]).toBe(100);
    // A new gain makes the touch controller take a new baseline, so the finger comes off first.
    ring.touchAt(null);
    await session.setTouchConfig({ enterThreshold: 180, holdThreshold: 140, noiseFloor: 50, releaseMs: 40, sensitivity: 1 });
    ring.touchAt(0.4);
    expect((await frame(session)).sensors[2]).toBe(200);
    ring.touchAt(null);
    await session.setTouchConfig({ enterThreshold: 180, holdThreshold: 140, noiseFloor: 50, releaseMs: 40, sensitivity: 0 });
    ring.touchAt(0.4);
    expect((await frame(session)).sensors[2]).toBe(255);
  });

  it('counts as a contact only above the enter threshold', async () => {
    const { ring, session } = await opened({ touch: { signal: 100 } });
    await session.enableNotifications('touch');
    ring.touchAt(0.6);
    expect((await frame(session)).active).toBe(false);
    await session.setTouchConfig({ enterThreshold: 70, holdThreshold: 55, noiseFloor: 20, releaseMs: 40, sensitivity: 3 });
    const touching = await frame(session);
    expect(touching.active).toBe(true);
    expect(touching.position).toBeCloseTo(0.6, 2);
  });

  it('takes a new baseline on request', async () => {
    const { ring, session } = await opened({ touch: { drift: [9, 9, 9, 9, 9, 9] } });
    await session.enableNotifications('touch');
    expect((await frame(session)).sensors).toEqual([9, 9, 9, 9, 9, 9]);
    const config = await session.recalibrateTouch();
    expect(config).toEqual(ring.touchConfig);
    expect(cases(ring)).toEqual(['recalibrateTouch']);
    expect((await frame(session)).sensors).toEqual([0, 0, 0, 0, 0, 0]);
  });

  it('a ring from before protocol 0.1.1 refuses to recalibrate', async () => {
    const { session } = await opened(PROTO_0_1_0);
    const error = await caught(session.recalibrateTouch());
    expect(error).toBeInstanceOf(RingCommandError);
    expect(error).toMatchObject({ status: AckStatus.UNSUPPORTED });
  });

  it('a finger left on the strip during a baseline becomes the new zero', async () => {
    const { ring, session } = await opened({ touch: { signal: 120 } });
    await session.enableNotifications('touch');
    ring.touchAt(0.2);
    await session.recalibrateTouch();
    expect((await frame(session)).sensors[1]).toBe(0);
  });

  describe('electrode by electrode', () => {
    const BASE = { enterThreshold: 180, holdThreshold: 140, noiseFloor: 50, releaseMs: 40, sensitivity: 3 };
    // The left end sits further from the shell and reads 45 % of the rest.
    const WEAK_END = { touch: { signal: 200, shares: [0.45, 1, 1, 1, 1, 1] } };

    it('status carries both lists, and a ring from before protocol 0.1.1 carries none', async () => {
      const { session } = await opened();
      expect(session.status?.touchConfig).toMatchObject({ electrodeSensitivityOffset: NO_OFFSETS, electrodeGainPct: UNIT_GAINS });
      const old = await opened(PROTO_0_1_0);
      expect(old.session.status?.touchConfig).toMatchObject({ electrodeSensitivityOffset: [], electrodeGainPct: [] });
      // The settings every ring has still work there.
      expect(await old.session.setTouchConfig(TOUCH)).toEqual({ ...TOUCH, electrodeSensitivityOffset: [], electrodeGainPct: [] });
    });

    it('a gain lets a weak electrode start a touch while the frame keeps the raw counts', async () => {
      const { ring, session } = await opened(WEAK_END);
      await session.enableNotifications('touch');
      ring.touchAt(0);
      const faint = await frame(session);
      expect(faint.sensors[0]).toBe(90);
      expect(faint.active).toBe(false);
      await session.setTouchConfig({ ...BASE, electrodeGainPct: [222, 100, 100, 100, 100, 100] });
      const seen = await frame(session);
      expect(seen.sensors[0]).toBe(90);
      expect(seen.active).toBe(true);
    });

    it('an offset changes that electrode alone and takes a new baseline', async () => {
      const { ring, session } = await opened({ touch: { ...WEAK_END.touch, drift: [5, 5, 5, 5, 5, 5] } });
      await session.enableNotifications('touch');
      await session.setTouchConfig({ ...BASE, electrodeSensitivityOffset: [-2, 0, 0, 0, 0, 0] });
      expect((await frame(session)).sensors).toEqual([0, 0, 0, 0, 0, 0]);
      ring.touchAt(0);
      // Controller setting 1 reads twice what setting 3 does: 90 becomes 180.
      expect((await frame(session)).sensors[0]).toBe(180);
      ring.touchAt(0.2);
      expect((await frame(session)).sensors[1]).toBe(200);
    });

    it('a list left out or empty keeps what the ring has', async () => {
      const { ring, session } = await opened(WEAK_END);
      const lists = { electrodeSensitivityOffset: [-1, 0, 0, 0, 0, 0], electrodeGainPct: [150, 100, 100, 100, 100, 100] };
      expect(await session.setTouchConfig({ ...BASE, ...lists })).toEqual({ ...BASE, ...lists });
      const applied = await session.setTouchConfig({ ...BASE, enterThreshold: 170 });
      expect(applied).toEqual({ ...BASE, enterThreshold: 170, ...lists });
      expect(ring.touchConfig).toEqual(applied);
      const again = await session.setTouchConfig({ ...BASE, electrodeSensitivityOffset: [], electrodeGainPct: [] });
      expect(again).toEqual({ ...BASE, ...lists });
    });

    it('the ring refuses a move of the whole strip that pushes an electrode off the scale', async () => {
      const { ring, session } = await opened(WEAK_END);
      await session.setTouchConfig({ ...BASE, electrodeSensitivityOffset: [-1, 0, 0, 0, 0, 0] });
      // Offsets stay when only `sensitivity` is sent: 0 - 1 is below the scale.
      const error = await caught(session.setTouchConfig({ ...BASE, sensitivity: 0 }));
      expect(error).toMatchObject({ status: AckStatus.RANGE, detail: 'electrodes: 6 values, level 0..3, gain 25..400' });
      expect(ring.touchConfig.sensitivity).toBe(3);
    });

    it('lists out of range are never sent', async () => {
      const { ring, session } = await opened(WEAK_END);
      const sent = ring.received.length;
      const refused = (config: Parameters<RingSession['setTouchConfig']>[0]) =>
        expect(session.setTouchConfig(config)).rejects.toBeInstanceOf(RangeError);
      await refused({ ...BASE, electrodeGainPct: [24, 100, 100, 100, 100, 100] });
      await refused({ ...BASE, electrodeGainPct: [401, 100, 100, 100, 100, 100] });
      await refused({ ...BASE, electrodeGainPct: [100, 100, 100] });
      await refused({ ...BASE, electrodeGainPct: [100, 100, 100, 100, 100, 100, 100] });
      await refused({ ...BASE, electrodeGainPct: [100.5, 100, 100, 100, 100, 100] });
      await refused({ ...BASE, electrodeSensitivityOffset: [1, 0, 0, 0, 0, 0] }); // 3 + 1 is above the scale.
      await refused({ ...BASE, sensitivity: 1, electrodeSensitivityOffset: [-2, 0, 0, 0, 0, 0] });
      await refused({ ...BASE, electrodeSensitivityOffset: [0, 0] });
      expect(ring.received.length).toBe(sent);
    });

    it('a ring from before protocol 0.1.1 is not sent lists it would silently drop', async () => {
      const { ring, session } = await opened(PROTO_0_1_0);
      const error = await caught(session.setTouchConfig({ ...BASE, electrodeGainPct: [200, 100, 100, 100, 100, 100] }));
      expect(error).toBeInstanceOf(Unsupported);
      expect((error as Error).message).toBe(
        'Per-electrode touch tuning needs a ring with protocol 0.1.1 or later (this one speaks 0.1.0).',
      );
      expect(ring.received).toHaveLength(0);
    });
  });
});
