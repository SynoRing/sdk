// A ring that exists only in memory, speaking the real wire format. It is a
// Transport: hand it to a RingSession to run an app or a test without
// hardware.
//
// What it takes from the protocol is exact: message shapes, the protocol
// version and capability rules, the Ack for every command, TimeReply before
// its Ack and ProfileApplied after, the orientation encoding, and how touch
// counts become a contact and a position. Timing, link parameters, waveforms
// and how strongly a finger reads on the strip are stand-ins, not
// measurements.
import { create, fromBinary, toBinary } from '@bufbuild/protobuf';

import { ACCEL_SCALE_G, GYRO_SCALE_DPS, QVAR_LSB_PER_MV } from '../codec.js';
import { RingDisconnected, RingNotFound } from '../errors.js';
import * as pb from '../gen/synoring_pb.js';
import { Quaternion } from '../orientation.js';
import type { NotifyChannel, Packet, ReadChannel, SmpChannel, Transport } from '../transport.js';
import type { TouchConfig } from '../types.js';
import { SimulatedSmp } from './simulated-smp.js';

export interface SimulatedRingOptions {
  name?: string;
  serial?: string;
  address?: string;
  fwVersion?: string;
  hwRevision?: string;
  /**
   * Protocol version the ring reports, as the wire number; the SDK's own by
   * default. With 100 (0.1.0) the ring behaves like one from before 0.1.1: no
   * Qvar, no touch recalibration, no per-electrode touch tuning.
   */
  protoVersion?: number;
  batteryPct?: number;
  charging?: boolean;
  /** Delay before replies and after power commands, milliseconds. */
  responseDelayMs?: number;
  /** Delay between the Ack of a profile change and its ProfileApplied, milliseconds. */
  profileAppliedDelayMs?: number;
  /** The ring offers on-device orientation (`capabilities.orientation`). Default true. */
  orientation?: boolean;
  /** A Qvar electrode is wired. It is reported, and carries data, from protocol 0.1.1 on. */
  qvar?: boolean;
  /** ATT MTU of the link, which bounds one write and one notification of the firmware update service. Default 247. */
  attMtu?: number;
  /** The largest request the firmware update service takes. Default 2475, as on a ring. */
  smpBufferSize?: number;
  /** How long the ring is away when it restarts, milliseconds. Default 0. */
  rebootMs?: number;
  /** The touch strip. Everything left out reads like an ideal strip: strong, even, silent, no drift. */
  touch?: {
    /** Counts a firm finger gives on the electrode under it, at the lowest gain. */
    signal?: number;
    /** Each electrode's share of that signal, left to right. */
    shares?: number[];
    /** Random counts added to every reading, 0 up to this. */
    noise?: number;
    /**
     * How far along the strip a finger is felt, as a share of the strip's
     * length: an electrode this far from the finger reads 37 % of what the
     * one under it does. 0.3 if left out, which puts a neighbour at 64 %.
     */
    reach?: number;
    /** Counts each idle electrode reads until the next baseline is taken. */
    drift?: number[];
    /** How long the chip is away while it takes a baseline, milliseconds. */
    settleMs?: number;
    /** Settings the ring starts with, over the defaults. */
    config?: Partial<{
      enterThreshold: number;
      holdThreshold: number;
      noiseFloor: number;
      releaseMs: number;
      sensitivity: number;
      electrodeSensitivityOffset: number[];
      electrodeGainPct: number[];
    }>;
  };
}

// Counts per unit of capacitance at each gain setting, relative to the lowest
// gain: 0.1, 0.2, 0.3, 0.4 pF per 50 counts (TouchConfig.sensitivity).
const GAIN = [4, 2, 4 / 3, 1];
// How far a finger's reading spreads along the strip, as a fraction of its
// length: about one and a half electrodes to either side. A stand-in.
const FINGER_WIDTH = 0.3;
// Idle readings go out about 20 times a second; contacts faster. Stand-ins.
const IDLE_FRAME_MS = 50;
const ACTIVE_FRAME_MS = 20;
// Protocol 0.1.1 added Qvar, RecalibrateTouch and per-electrode touch tuning.
const PROTO_0_1_1 = 101;

const ODR_HZ = [30, 60, 120, 240, 480, 960];
const ORIENTATION_MAX_HZ = 480;
const QVAR_MAX_HZ = 240;

// 1.25 ms units. IDLE is a 45 ms interval on which the ring may skip 30
// events while it has nothing to send; the others are stand-ins.
const LINKS: Record<number, { ci: number; latency: number }> = {
  [pb.StreamProfile.PROFILE_IDLE]: { ci: 36, latency: 30 },
  [pb.StreamProfile.PROFILE_REALTIME]: { ci: 12, latency: 0 },
  [pb.StreamProfile.PROFILE_RECORD]: { ci: 24, latency: 0 },
  [pb.StreamProfile.PROFILE_TRANSFER]: { ci: 12, latency: 0 },
};
const IDLE_LINK = LINKS[pb.StreamProfile.PROFILE_IDLE]!;

const DEFAULT_IMU = { odrHz: 240, accelFsG: 4, gyroFsDps: 2000, batchSize: 2, orientation: false };

let bootCounter = 0;

export class SimulatedRing implements Transport {
  address: string;
  onPacket: ((packet: Packet) => void) | null = null;
  onDisconnect: (() => void) | null = null;

  /** Test control: accept commands but never answer them. */
  silent = false;
  /** Test control: nothing answers a connection attempt (asleep or out of range). */
  unreachable = false;
  /** Test control: reject the next command with this AckStatus value, once. */
  failNext: number | null = null;
  /** Every command received, oldest first. */
  readonly received: pb.Command[] = [];
  /**
   * The firmware update service and the image slots behind it. After an
   * update the ring restarts and reports the version of the uploaded image.
   */
  readonly firmware: SimulatedSmp;

  name: string;
  serial: string;
  fwVersion: string;
  hwRevision: string;
  protoVersion: number;
  batteryPct: number;
  charging: boolean;

  private readonly responseDelayMs: number;
  private readonly rebootMs: number;
  private readonly profileAppliedDelayMs: number;
  private connected = false;
  private readonly subscribed = new Set<NotifyChannel>();
  private bootId = 0n;
  private bootedAtMs = 0;
  private streaming = false;
  private streamTimer: ReturnType<typeof setInterval> | null = null;
  private seq = 0;
  private phase = 0;
  private readonly orientationOffered: boolean;
  private readonly qvarWired: boolean;
  private sampleCount = 0;
  private imu = { ...DEFAULT_IMU };
  private profile: pb.StreamProfile = pb.StreamProfile.PROFILE_IDLE;
  private profilePending = false;
  private link = { ...IDLE_LINK, phy: 2 };
  private touch = {
    enterThreshold: 180,
    holdThreshold: 140,
    noiseFloor: 50,
    releaseMs: 40,
    sensitivity: 3,
    electrodeSensitivityOffset: [0, 0, 0, 0, 0, 0],
    electrodeGainPct: [100, 100, 100, 100, 100, 100],
  };
  private policy = { idleTimeoutS: 600, wakeOnTouch: true, wakeOnMotion: true, lowBatteryStandby: true };
  private lastOff: pb.PowerAction | null = null;
  private readonly strip: { signal: number; shares: number[]; noise: number; reach: number; settleMs: number };
  private drift: number[];
  private finger: { position: number; pressure: number } | null = null;
  private tracker = { active: false, releasing: false, releaseAt: 0, position: -1 };
  private touchTimer: ReturnType<typeof setTimeout> | null = null;
  private settling = false;
  private seed = 1;

  constructor(options: SimulatedRingOptions = {}) {
    this.serial = options.serial ?? 'SIM0000000007A90';
    // The default name ends in the last four characters of the serial, as a ring's does.
    this.name = options.name ?? `SynoRing_${this.serial.slice(-4)}`;
    this.address = options.address ?? `sim:${this.serial}`;
    this.fwVersion = options.fwVersion ?? '0.0.0-sim';
    this.hwRevision = options.hwRevision ?? 'sim';
    this.protoVersion = options.protoVersion ?? pb.ProtocolVersion.PROTO_VERSION;
    this.orientationOffered = options.orientation ?? true;
    this.qvarWired = options.qvar ?? false;
    this.batteryPct = options.batteryPct ?? 78;
    this.charging = options.charging ?? false;
    this.responseDelayMs = options.responseDelayMs ?? 0;
    this.rebootMs = options.rebootMs ?? 0;
    this.firmware = new SimulatedSmp(
      { isConnected: () => this.connected, restart: () => this.restart(), delayMs: this.responseDelayMs },
      { attMtu: options.attMtu, bufferSize: options.smpBufferSize, version: this.fwVersion },
    );
    this.profileAppliedDelayMs = options.profileAppliedDelayMs ?? 0;
    const strip = options.touch ?? {};
    this.strip = {
      signal: strip.signal ?? 220,
      shares: strip.shares ?? [1, 1, 1, 1, 1, 1],
      noise: strip.noise ?? 0,
      reach: strip.reach ?? FINGER_WIDTH,
      settleMs: strip.settleMs ?? 0,
    };
    this.drift = [...(strip.drift ?? [0, 0, 0, 0, 0, 0])];
    this.touch = { ...this.touch, ...strip.config };
    this.boot();
  }

  /** The touch settings the ring holds, as its status reports them, for assertions. */
  get touchConfig(): Required<TouchConfig> {
    const { electrodeSensitivityOffset, electrodeGainPct, ...scalars } = this.touch;
    const lists = this.hasElectrodeTuning();
    return {
      ...scalars,
      electrodeSensitivityOffset: lists ? [...electrodeSensitivityOffset] : [],
      electrodeGainPct: lists ? [...electrodeGainPct] : [],
    };
  }

  /** The persisted power policy, for assertions. */
  get powerPolicy(): Readonly<{ idleTimeoutS: number; wakeOnTouch: boolean; wakeOnMotion: boolean; lowBatteryStandby: boolean }> {
    return this.policy;
  }

  private hasElectrodeTuning(): boolean {
    return this.protoVersion >= PROTO_0_1_1;
  }

  private hasQvar(): boolean {
    return this.qvarWired && this.protoVersion >= PROTO_0_1_1;
  }

  /** Counts per unit of capacitance on electrode i with the current settings, relative to the lowest gain. */
  private chipGain(i: number): number {
    return GAIN[this.touch.sensitivity + this.touch.electrodeSensitivityOffset[i]!] ?? 1;
  }

  // A boot gives a new identity, restarts device time and puts the stream
  // configuration back to its defaults. Touch settings, the power policy and
  // the name are stored and survive.
  private boot(): void {
    bootCounter += 1;
    this.bootId = BigInt(Date.now()) * 1000n + BigInt(bootCounter);
    this.bootedAtMs = performance.now();
    this.streaming = false;
    this.imu = { ...DEFAULT_IMU };
    this.profile = pb.StreamProfile.PROFILE_IDLE;
    this.profilePending = false;
    this.link = { ...IDLE_LINK, phy: 2 };
    this.seq = 0;
  }

  async connect(): Promise<void> {
    if (this.unreachable) throw new RingNotFound(`Ring not found (${this.name}); move it closer or wake it.`);
    this.connected = true;
  }

  async disconnect(): Promise<void> {
    this.stopTimer();
    this.stopTouch();
    this.connected = false;
    this.firmware.linkDown();
    this.subscribed.clear();
    // With no central the firmware stops streaming and falls back to IDLE.
    this.streaming = false;
    this.profile = pb.StreamProfile.PROFILE_IDLE;
    this.profilePending = false;
    this.link = { ...IDLE_LINK, phy: 2 };
  }

  /** Test control: the link drops as if the ring went out of range. */
  dropLink(): void {
    if (!this.connected) return;
    void this.disconnect();
    this.onDisconnect?.();
  }

  /** Open the firmware update service (see `firmware`). */
  async smp(): Promise<SmpChannel> {
    if (!this.connected) throw new RingDisconnected('Ring is disconnected.');
    return this.firmware.open();
  }

  // A reset through the update service: the bootloader picks the image, the
  // link drops and the ring is away for a moment.
  private restart(): void {
    this.fwVersion = this.firmware.bootImage();
    this.unreachable = true;
    this.dropLink();
    setTimeout(() => {
      this.unreachable = false;
      this.boot();
    }, this.rebootMs);
  }

  /** Test control: the ring becomes reachable again after standby or ship mode. */
  wake(): void {
    if (!this.unreachable) return;
    this.unreachable = false;
    this.boot();
  }

  async read(channel: ReadChannel): Promise<Uint8Array> {
    if (!this.connected) throw new RingDisconnected('Ring is disconnected; wait for reconnection.');
    return channel === 'info' ? this.infoBytes() : this.statusBytes();
  }

  async subscribe(channel: NotifyChannel): Promise<void> {
    if (!this.connected) throw new RingDisconnected('Ring is disconnected.');
    this.subscribed.add(channel);
    if (channel === 'touch' && !this.touchTimer) this.scheduleTouch();
  }

  async unsubscribe(channel: NotifyChannel): Promise<void> {
    this.subscribed.delete(channel);
    if (channel === 'touch') this.stopTouch();
  }

  async write(data: Uint8Array): Promise<void> {
    if (!this.connected) throw new RingDisconnected('Ring is disconnected; command was not sent.');
    const command = fromBinary(pb.CommandSchema, data);
    this.received.push(command);
    if (this.silent) return;
    setTimeout(() => this.handle(command), this.responseDelayMs);
  }

  /**
   * Put a finger on the strip at `position` (0 left to 1 right), or lift it
   * with null. `pressure` scales how strongly it reads. While touch is
   * subscribed, frames follow by themselves: the six readings, and the
   * contact and position the ring's tracker makes of them with the current
   * settings.
   */
  touchAt(position: number | null, pressure = 1): void {
    this.finger = position === null ? null : { position, pressure };
  }

  /** touchAt, plus one frame at once. A lift is reported right away, without the release grace. */
  emitTouch(position: number | null): void {
    this.touchAt(position);
    if (position === null) this.tracker = { active: false, releasing: false, releaseAt: 0, position: -1 };
    this.touchFrame();
  }

  private fingerSignal(i: number): number {
    const finger = this.finger;
    if (!finger) return 0;
    const reach = Math.exp(-(((i / 5 - finger.position) / this.strip.reach) ** 2));
    return this.strip.signal * finger.pressure * this.strip.shares[i]! * this.chipGain(i) * reach;
  }

  private readings(): number[] {
    if (this.settling) return [0, 0, 0, 0, 0, 0];
    return this.strip.shares.map((_, i) => {
      this.seed = (this.seed * 1664525 + 1013904223) >>> 0;
      const noise = (this.seed / 2 ** 32) * this.strip.noise;
      // Difference counts are reported within 0..255.
      return Math.max(0, Math.min(255, Math.round(this.fingerSignal(i) + this.drift[i]! + noise)));
    });
  }

  // The ring's touch tracker: enter and hold thresholds, a release grace, and
  // a position from the centroid of the electrodes around the strongest one.
  private track(raw: number[], nowMs: number): void {
    const c = this.touch;
    const t = this.tracker;
    // The tracker works on scaled counts; the frame carries the raw ones.
    const s = raw.map((value, i) => Math.trunc((value * c.electrodeGainPct[i]!) / 100));
    let peak = 0;
    let strongest = 0;
    s.forEach((value, i) => {
      if (value > peak) {
        peak = value;
        strongest = i;
      }
    });
    if (peak < (t.active ? c.holdThreshold : c.enterThreshold)) {
      if (t.active && !t.releasing) {
        t.releasing = true;
        t.releaseAt = nowMs;
      }
      if (t.releasing && nowMs - t.releaseAt >= c.releaseMs) {
        t.active = false;
        t.releasing = false;
      }
      if (!t.active) t.position = -1;
      return;
    }
    let left = strongest;
    let right = strongest;
    while (left > 0 && s[left - 1]! > c.noiseFloor) left -= 1;
    while (right < 5 && s[right + 1]! > c.noiseFloor) right += 1;
    let sum = 0;
    let moment = 0;
    for (let i = left; i <= right; i += 1) {
      const weight = s[i]! - c.noiseFloor;
      sum += weight;
      moment += i * weight;
    }
    t.position = Math.floor((moment * 200 + Math.floor(sum / 2)) / sum);
    t.active = true;
    t.releasing = false;
  }

  private touchFrame(): void {
    const sensors = this.readings();
    this.track(sensors, performance.now());
    this.notify(
      'touch',
      toBinary(
        pb.TouchFrameSchema,
        create(pb.TouchFrameSchema, {
          active: this.tracker.active,
          position: this.tracker.position,
          sensors,
          tDevUs: this.nowUs(),
          bootId: this.bootId,
        }),
      ),
    );
  }

  private scheduleTouch(): void {
    this.touchTimer = setTimeout(
      () => {
        this.touchFrame();
        if (this.touchTimer) this.scheduleTouch();
      },
      this.tracker.active ? ACTIVE_FRAME_MS : IDLE_FRAME_MS,
    );
  }

  private stopTouch(): void {
    if (this.touchTimer) clearTimeout(this.touchTimer);
    this.touchTimer = null;
    this.tracker = { active: false, releasing: false, releaseAt: 0, position: -1 };
  }

  /**
   * The chip restarts and takes whatever it reads now as zero, a finger
   * included. Until it is back the strip reports no contact.
   */
  private rebaseline(done: () => void): void {
    this.drift = this.strip.shares.map((_, i) => -this.fingerSignal(i));
    this.tracker = { active: false, releasing: false, releaseAt: 0, position: -1 };
    this.settling = true;
    setTimeout(() => {
      this.settling = false;
      done();
    }, this.strip.settleMs);
  }

  /**
   * What an electrode on the skin reads, in raw counts (78 to the
   * millivolt): an offset that drifts slowly, mains hum at 50 Hz, and a
   * short two-beat transient every 1.6 s standing in for a finger movement.
   */
  private qvarLsb(sec: number): number {
    const beat = (p: number): number =>
      p < 0 || p > 0.3 ? 0 : 24 * Math.exp(-p / 0.07) * Math.sin((2 * Math.PI * p) / 0.16);
    const p = sec % 1.6;
    const mv =
      -38 +
      6 * Math.sin(2 * Math.PI * 0.05 * sec) +
      5 * Math.sin(2 * Math.PI * 50 * sec) +
      1.2 * Math.sin(2 * Math.PI * 150 * sec + 0.6) +
      beat(p) +
      0.8 * beat(p - 0.24) +
      (Math.random() - 0.5);
    return Math.round(mv * QVAR_LSB_PER_MV);
  }

  /** The pose at the current phase: a slow turn about the vertical with a small wobble in tilt. */
  private pose(): Quaternion {
    const axis = (x: number, y: number, z: number, angle: number): Quaternion =>
      new Quaternion(Math.cos(angle / 2), x * Math.sin(angle / 2), y * Math.sin(angle / 2), z * Math.sin(angle / 2));
    const yaw = axis(0, 0, 1, this.phase * 0.1);
    const pitch = axis(0, 1, 0, 0.05 * Math.cos(this.phase * 0.7));
    const roll = axis(1, 0, 0, 0.05 * Math.sin(this.phase));
    return yaw.multiply(pitch).multiply(roll).normalized();
  }

  private nowUs(): bigint {
    return BigInt(Math.max(0, Math.round((performance.now() - this.bootedAtMs) * 1000)));
  }

  private notify(channel: NotifyChannel, data: Uint8Array): void {
    if (!this.connected || !this.subscribed.has(channel)) return;
    this.onPacket?.({ channel, data, arrivalMs: performance.now() });
  }

  private event(event: pb.Event['event']): void {
    this.notify('event', toBinary(pb.EventSchema, create(pb.EventSchema, { event })));
  }

  private ack(reqId: number, status: pb.AckStatus = pb.AckStatus.ACK_OK, detail = ''): void {
    this.event({ case: 'ack', value: create(pb.AckSchema, { reqId, status, detail }) });
  }

  private infoBytes(): Uint8Array {
    return toBinary(
      pb.DeviceInfoSchema,
      create(pb.DeviceInfoSchema, {
        protoVersion: this.protoVersion,
        serial: this.serial,
        model: 'SynoRing',
        hwRevision: this.hwRevision,
        fwVersion: this.fwVersion,
        name: this.name,
        imu: { model: 'SIM-IMU', id: 1, present: true },
        touch: { model: 'SIM-TOUCH', id: 1, present: true, electrodes: 6 },
        caps: {
          odrHz: ODR_HZ,
          accelFsG: [2, 4, 8, 16],
          gyroFsDps: [250, 500, 1000, 2000],
          batchMin: 1,
          batchMax: 12,
          profiles: [
            pb.StreamProfile.PROFILE_IDLE,
            pb.StreamProfile.PROFILE_REALTIME,
            pb.StreamProfile.PROFILE_RECORD,
            pb.StreamProfile.PROFILE_TRANSFER,
            pb.StreamProfile.PROFILE_CUSTOM,
          ],
          ota: true,
          orientation: this.orientationOffered,
          orientationMaxHz: this.orientationOffered ? ORIENTATION_MAX_HZ : 0,
          qvar: this.hasQvar(),
        },
        bootId: this.bootId,
      }),
    );
  }

  private statusBytes(): Uint8Array {
    const touch = this.touchConfig;
    return toBinary(
      pb.DeviceStatusSchema,
      create(pb.DeviceStatusSchema, {
        batteryPct: this.batteryPct,
        charging: this.charging,
        vinPresent: this.charging,
        fwVersion: this.fwVersion,
        uptimeMs: this.nowUs() / 1000n,
        streaming: this.streaming,
        odrHz: this.imu.odrHz,
        accelFsG: this.imu.accelFsG,
        gyroFsDps: this.imu.gyroFsDps,
        batchSize: this.imu.batchSize,
        orientation: this.imu.orientation,
        profile: this.profile,
        connIntervalUs: this.link.ci * 1250,
        connLatency: this.link.latency,
        phy: this.link.phy,
        power: {
          wakeReason: this.lastOff === null ? pb.WakeReason.WAKE_POWER_ON : pb.WakeReason.WAKE_RESET,
          lastOffReason: this.lastOff ?? pb.PowerAction.POWER_STANDBY,
          hasLastOff: this.lastOff !== null,
        },
        touchConfig: {
          ...touch,
          electrodeSensitivityOffset: [...touch.electrodeSensitivityOffset],
          electrodeGainPct: [...touch.electrodeGainPct],
        },
        bootId: this.bootId,
      }),
    );
  }

  private handle(command: pb.Command): void {
    if (!this.connected) return;
    const req = command.reqId;
    const c = command.cmd;
    if (this.failNext !== null) {
      this.ack(req, this.failNext as pb.AckStatus, 'injected failure');
      this.failNext = null;
      return;
    }
    switch (c.case) {
      case 'startStream':
        this.streaming = true;
        this.startTimer();
        this.ack(req);
        break;
      case 'stopStream':
        this.streaming = false;
        this.stopTimer();
        this.ack(req);
        break;
      case 'getDeviceStatus':
        this.notify('status', this.statusBytes());
        this.ack(req);
        return;
      case 'setImuConfig': {
        const v = c.value;
        if (v.orientation && !this.orientationOffered) {
          this.ack(req, pb.AckStatus.ACK_ERR_UNSUPPORTED, 'no orientation output');
          return;
        }
        if (
          !ODR_HZ.includes(v.odrHz) ||
          !(v.accelFsG in ACCEL_SCALE_G) ||
          !(v.gyroFsDps in GYRO_SCALE_DPS) ||
          v.batchSize < 1 ||
          v.batchSize > 12 ||
          // Above its own rate the fusion output is repeated for two samples.
          (v.orientation && v.odrHz > ORIENTATION_MAX_HZ && v.batchSize % 2 !== 0)
        ) {
          this.ack(req, pb.AckStatus.ACK_ERR_RANGE, 'invalid config');
          return;
        }
        this.imu = {
          odrHz: v.odrHz,
          accelFsG: v.accelFsG,
          gyroFsDps: v.gyroFsDps,
          batchSize: v.batchSize,
          orientation: v.orientation,
        };
        if (this.streaming) this.startTimer();
        this.ack(req);
        break;
      }
      case 'setStreamProfile': {
        const v = c.value;
        // One profile change at a time: the next is refused until ProfileApplied went out.
        if (this.profilePending) {
          this.ack(req, pb.AckStatus.ACK_ERR_BUSY, 'profile rejected');
          return;
        }
        const custom = v.profile === pb.StreamProfile.PROFILE_CUSTOM ? v.custom : undefined;
        if (!(v.profile in LINKS) && !custom) {
          this.ack(req, pb.AckStatus.ACK_ERR_RANGE, 'profile rejected');
          return;
        }
        this.profile = v.profile;
        this.link = custom
          ? { ci: custom.ciMax, latency: custom.latency, phy: custom.phy }
          : { ...(LINKS[v.profile] ?? IDLE_LINK), phy: 2 };
        const boot = this.bootId;
        const applied = (): void => {
          if (!this.profilePending || this.bootId !== boot) return;
          this.profilePending = false;
          this.event({
            case: 'profileApplied',
            value: create(pb.ProfileAppliedSchema, {
              reqId: req,
              profile: this.profile,
              ciActual: this.link.ci,
              latencyActual: this.link.latency,
              phyActual: this.link.phy,
            }),
          });
        };
        this.profilePending = true;
        this.ack(req);
        if (this.profileAppliedDelayMs > 0) setTimeout(applied, this.profileAppliedDelayMs);
        else applied();
        break;
      }
      case 'setDeviceName':
        this.name = c.value.name;
        this.ack(req);
        break;
      case 'getDeviceTime': {
        const now = this.nowUs();
        this.event({
          case: 'timeReply',
          value: create(pb.TimeReplySchema, { reqId: req, tDevUs: now, tDevTxUs: now, bootId: this.bootId }),
        });
        this.ack(req);
        break;
      }
      case 'setPowerPolicy': {
        const v = c.value;
        if (!v.wakeOnTouch && !v.wakeOnMotion) {
          this.ack(req, pb.AckStatus.ACK_ERR_RANGE, 'invalid policy');
          return;
        }
        this.policy = {
          idleTimeoutS: v.idleTimeoutS,
          wakeOnTouch: v.wakeOnTouch,
          wakeOnMotion: v.wakeOnMotion,
          lowBatteryStandby: v.lowBatteryStandby,
        };
        this.ack(req);
        break;
      }
      case 'setTouchConfig': {
        const v = c.value;
        if (
          !(
            v.noiseFloor < v.holdThreshold &&
            v.holdThreshold < v.enterThreshold &&
            v.enterThreshold <= 255 &&
            v.releaseMs <= 250 &&
            v.sensitivity <= 3
          )
        ) {
          this.ack(req, pb.AckStatus.ACK_ERR_RANGE, 'require floor < hold < enter <= 255');
          return;
        }
        // A ring from before 0.1.1 does not know the lists and skips them.
        // Later, an empty list keeps what is set and any other length than six is refused.
        const lists = this.hasElectrodeTuning();
        const offsets =
          lists && v.electrodeSensitivityOffset.length ? [...v.electrodeSensitivityOffset] : this.touch.electrodeSensitivityOffset;
        const gains = lists && v.electrodeGainPct.length ? [...v.electrodeGainPct] : this.touch.electrodeGainPct;
        const levels = offsets.map((offset) => v.sensitivity + offset);
        if (
          offsets.length !== 6 ||
          gains.length !== 6 ||
          offsets.some((offset) => offset < -3 || offset > 3) ||
          levels.some((level) => level < 0 || level > 3) ||
          gains.some((gain) => gain < 25 || gain > 400)
        ) {
          this.ack(req, pb.AckStatus.ACK_ERR_RANGE, 'electrodes: 6 values, level 0..3, gain 25..400');
          return;
        }
        // A new chip setting on any electrode restarts the chip, which takes
        // a new baseline; thresholds and the gains the ring applies itself do not.
        const restart = levels.some(
          (level, i) => level !== this.touch.sensitivity + this.touch.electrodeSensitivityOffset[i]!,
        );
        this.touch = {
          enterThreshold: v.enterThreshold,
          holdThreshold: v.holdThreshold,
          noiseFloor: v.noiseFloor,
          releaseMs: v.releaseMs,
          sensitivity: v.sensitivity,
          electrodeSensitivityOffset: offsets,
          electrodeGainPct: gains,
        };
        if (restart) this.rebaseline(() => this.ack(req));
        else this.ack(req);
        break;
      }
      case 'recalibrateTouch':
        // A command the ring does not know is answered with ACK_ERR_UNSUPPORTED.
        if (this.protoVersion < PROTO_0_1_1) this.ack(req, pb.AckStatus.ACK_ERR_UNSUPPORTED);
        else this.rebaseline(() => this.ack(req));
        break;
      case 'power': {
        const action = c.value.action;
        if (action === pb.PowerAction.POWER_SHIP && !this.charging) {
          this.ack(req, pb.AckStatus.ACK_ERR_UNSUPPORTED, 'charger required');
          return;
        }
        this.ack(req);
        setTimeout(() => {
          this.lastOff = action;
          const sleeps = action === pb.PowerAction.POWER_STANDBY || action === pb.PowerAction.POWER_SHIP;
          if (sleeps) this.unreachable = true;
          else this.boot();
          this.dropLink();
        }, this.responseDelayMs);
        break;
      }
      default:
        this.ack(req, pb.AckStatus.ACK_ERR_UNSUPPORTED, 'unknown command');
    }
    if (c.case !== 'power') this.notify('status', this.statusBytes());
  }

  private startTimer(): void {
    this.stopTimer();
    let first = true;
    this.seq = 0;
    const { odrHz, accelFsG, gyroFsDps, orientation } = this.imu;
    // With orientation on, a packet holds at most 9 samples (10 at 960 Hz) whatever was requested.
    const count = orientation ? Math.min(this.imu.batchSize, odrHz > ORIENTATION_MAX_HZ ? 10 : 9) : this.imu.batchSize;
    const periodMs = Math.max(4, (1000 * count) / odrHz);
    const accelLsb = 1 / (ACCEL_SCALE_G[accelFsG] ?? 0.000122);
    const gyroLsb = 1 / (GYRO_SCALE_DPS[gyroFsDps] ?? 0.07);
    // Qvar is carried at IMU rates up to 240 Hz and is 0 above.
    const qvar = this.hasQvar() && odrHz <= QVAR_MAX_HZ;
    // Above its own rate the fusion output is repeated for two samples.
    const repeat = odrHz > ORIENTATION_MAX_HZ ? 2 : 1;
    let held: Quaternion = Quaternion.IDENTITY;
    this.streamTimer = setInterval(() => {
      const quats = new Uint8Array(orientation ? 6 * count : 0);
      const view = new DataView(quats.buffer);
      const samples = Array.from({ length: count }, (_, i) => {
        this.phase += 0.05;
        this.sampleCount += 1;
        const pose = this.pose();
        // At rest the accelerometer reads 1 g along the reference frame's Z axis, seen from the sensor.
        const up = pose.conjugate().rotate([0, 0, 1]);
        if (orientation) {
          // Entries are the identity until the fusion block has produced its first value.
          if (!(first && i === 0) && i % repeat === 0) held = pose;
          view.setInt16(6 * i, Math.round(held.x * 32767), true);
          view.setInt16(6 * i + 2, Math.round(held.y * 32767), true);
          view.setInt16(6 * i + 4, Math.round(held.z * 32767), true);
        }
        return {
          ax: Math.round(up[0] * accelLsb),
          ay: Math.round(up[1] * accelLsb),
          az: Math.round(up[2] * accelLsb),
          gx: Math.round(Math.sin(this.phase * 1.3) * 14 * gyroLsb),
          gy: Math.round(Math.cos(this.phase) * 8.4 * gyroLsb),
          gz: Math.round(Math.sin(this.phase * 0.4) * 2.8 * gyroLsb),
          qvar: qvar ? this.qvarLsb(this.sampleCount / odrHz) : 0,
        };
      });
      // The timestamp is that of the first sample: the batch was filled before it is sent.
      const spanUs = BigInt(Math.round((count * 1e6) / odrHz));
      const now = this.nowUs();
      this.notify(
        'imu',
        toBinary(
          pb.ImuBatchSchema,
          create(pb.ImuBatchSchema, {
            odrHz,
            seq: this.seq,
            samples,
            tDevUs: now > spanUs ? now - spanUs : 0n,
            streamBoundary: first,
            bootId: this.bootId,
            orientation: quats,
          }),
        ),
      );
      this.seq = (this.seq + 1) >>> 0;
      first = false;
    }, periodMs);
  }

  private stopTimer(): void {
    if (this.streamTimer !== null) clearInterval(this.streamTimer);
    this.streamTimer = null;
  }
}
