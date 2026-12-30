// Public data models in physical units. Nothing outside codec.ts touches the
// generated protobuf types.
import type { Diagnostics } from './diagnostics.js';
import type { Quaternion } from './orientation.js';

/** Firmware stream modes. */
export enum StreamProfile {
  IDLE = 0,
  REALTIME = 1,
  RECORD = 2,
  TRANSFER = 3,
  CUSTOM = 4,
}

export enum PowerAction {
  STANDBY = 0,
  SHIP = 1,
  REBOOT_SOFT = 2,
  REBOOT_HARD = 3,
}

/** Wire AckStatus values. */
export enum AckStatus {
  OK = 0,
  INVALID = 1,
  UNSUPPORTED = 2,
  BUSY = 3,
  RANGE = 4,
}

/**
 * Requested sensor settings.
 *
 * `orientation` turns on the on-device orientation output; it needs
 * `info.capabilities.orientation`. Left out, it is off.
 */
export interface ImuConfig {
  odrHz: number;
  accelFsG: number;
  gyroFsDps: number;
  batchSize: number;
  orientation?: boolean;
}

export const DEFAULT_IMU_CONFIG: Readonly<Required<ImuConfig>> = {
  odrHz: 240,
  accelFsG: 4,
  gyroFsDps: 2000,
  batchSize: 2,
  orientation: false,
};

/** Custom link profile. Connection intervals use 1.25 ms units. */
export interface CustomProfile {
  batchSize: number;
  ciMin: number;
  ciMax: number;
  latency: number;
  phy: number;
  onTxFull: number;
  bufferMs: number;
  /**
   * Motion gate in dps, 0..100 (0 = off). While the gyro rests, the firmware
   * sends one averaged sample every 0.25 s instead of every batch.
   */
  motionGateDps: number;
}

export const DEFAULT_CUSTOM_PROFILE: Readonly<CustomProfile> = {
  batchSize: 2,
  ciMin: 6,
  ciMax: 12,
  latency: 0,
  phy: 2,
  onTxFull: 0,
  bufferMs: 0,
  motionGateDps: 0,
};

/** Detected sensor identity. */
export interface SensorInfo {
  model: string;
  id: number;
  present: boolean;
  electrodes: number;
}

/**
 * Settings the firmware supports.
 *
 * With orientation enabled its output rate equals the ODR up to
 * `orientationMaxHz`; above that, values update at `orientationMaxHz` and
 * repeat between updates. `qvar` says that a Qvar electrode is wired: only
 * then do samples carry `ImuSample.qvarMv`.
 */
export interface Capabilities {
  odrHz: number[];
  accelFsG: number[];
  gyroFsDps: number[];
  /** Inclusive [min, max]. */
  batchSize: [number, number];
  profiles: StreamProfile[];
  ota: boolean;
  /** Power actions available at run time. */
  power: { hardResetOnBattery: boolean; shipOnBattery: boolean };
  orientation: boolean;
  orientationMaxHz: number;
  qvar: boolean;
}

/**
 * Static identity, read once per connection.
 *
 * `name` is the advertised name: for display only, never used to find or
 * select a ring. `bootId` changes on every device boot. `protoVersion` is the
 * protocol version as sent on the wire (101 for 0.1.1); `protocol` is the
 * same as text.
 */
export interface DeviceInfo {
  serial: string;
  model: string;
  hwRevision: string;
  fwVersion: string;
  protoVersion: number;
  protocol: string;
  /** Platform device identifier; not a MAC address on every platform. */
  address: string;
  name: string;
  imu: SensorInfo;
  touch: SensorInfo;
  capabilities: Capabilities;
  /** 16 hex digits, or null when the ring reports none. */
  bootId: string | null;
}

/** Battery and charger state. `percent` is null while no estimate exists. */
export interface Battery {
  percent: number | null;
  charging: boolean;
  vinPresent: boolean;
  chargeDone: boolean;
}

/** Negotiated link values. */
export interface LinkParams {
  connIntervalMs: number;
  latency: number;
  phy: number;
}

/** Boot reason and previous power action. */
export interface PowerState {
  /** POWER_ON, TOUCH, MOTION, CHARGER, RESET or UNKNOWN; a value this SDK does not know is its number as text. */
  wakeReason: string;
  /** STANDBY, SHIP, REBOOT_SOFT or REBOOT_HARD; null when the ring has none recorded. */
  lastOffReason: string | null;
}

/** Persistent idle and wake policy. */
export interface PowerPolicy {
  idleTimeoutS: number;
  wakeOnTouch: boolean;
  wakeOnMotion: boolean;
  lowBatteryStandby: boolean;
}

export const DEFAULT_POWER_POLICY: Readonly<PowerPolicy> = {
  idleTimeoutS: 600,
  wakeOnTouch: true,
  wakeOnMotion: true,
  lowBatteryStandby: true,
};

/** How many electrodes the touch strip has; per-electrode lists have this many entries. */
export const TOUCH_ELECTRODES = 6;

/**
 * Touch tuning, stored on the device across reboots.
 *
 * sensitivity: 0=0.1, 1=0.2, 2=0.3, 3=0.4 pF per 50 counts; 3 is the lowest
 * gain. Changing sensitivity recalibrates the touch controller: release the
 * electrodes first. Threshold-only updates do not recalibrate.
 *
 * Per-electrode tuning (protocol 0.1.1 and later): six values each, in the
 * order of `TouchFrame.sensors` (physical left to right).
 *
 * electrodeSensitivityOffset: added to `sensitivity` to give that electrode's
 * setting in the touch controller; every sum must stay within 0..3. Changing
 * an effective value recalibrates the controller like a `sensitivity` change.
 *
 * electrodeGainPct: 25..400, 100 = unchanged. The ring scales that
 * electrode's count by it before the thresholds, the noise floor and the
 * position are evaluated; `TouchFrame.sensors` stay unscaled.
 *
 * In a request a list that is left out or empty keeps the ring's current
 * values. A config read from the ring always carries both lists; they are
 * empty when the ring has no per-electrode tuning.
 */
export interface TouchConfig {
  enterThreshold: number;
  holdThreshold: number;
  noiseFloor: number;
  releaseMs: number;
  sensitivity: number;
  electrodeSensitivityOffset?: readonly number[];
  electrodeGainPct?: readonly number[];
}

export const DEFAULT_TOUCH_CONFIG: Readonly<TouchConfig> = {
  enterThreshold: 180,
  holdThreshold: 140,
  noiseFloor: 50,
  releaseMs: 40,
  sensitivity: 3,
};

/**
 * Dynamic device state.
 *
 * `diagnostics` belongs to the unstable diagnostic tier (see diagnostics.ts).
 */
export interface DeviceStatus {
  battery: Battery;
  uptimeMs: number;
  streaming: boolean;
  imuConfig: Required<ImuConfig>;
  profile: StreamProfile;
  link: LinkParams;
  power: PowerState;
  drops: number;
  /** Null when the ring reports no touch settings. */
  touchConfig: Required<TouchConfig> | null;
  bootId: string | null;
  diagnostics: Diagnostics;
}

/**
 * Acceleration in g, rotation rate in degrees/s, optional orientation.
 *
 * `orientation` is null unless the stream was started with orientation
 * enabled.
 *
 * `qvarMv` is the potential at the Qvar electrode in millivolts, unfiltered,
 * converted with the sensor's typical 78 counts per mV. It is null unless
 * `info.capabilities.qvar`. The ring carries Qvar at IMU rates up to 240 Hz;
 * at 480 and 960 Hz the value is 0.
 */
export interface ImuSample {
  /** Device time axis, microseconds since boot. */
  tDevUs: number;
  /** Sample time on the host clock, milliseconds on the `Date.now()` scale (fractional). */
  tHostMs: number;
  accelG: [number, number, number];
  gyroDps: [number, number, number];
  orientation: Quaternion | null;
  qvarMv: number | null;
}

/** One notification: a sequenced batch of samples. */
export interface ImuBatch {
  tDevUs: number;
  /** Host time of the first sample, milliseconds on the `Date.now()` scale. */
  tHostMs: number;
  seq: number;
  odrHz: number;
  streamBoundary: boolean;
  samples: ImuSample[];
  bootId: string | null;
  /** Identifies the clock calibration `tHostMs` was computed with; 0 before the first one. */
  calibrationId: number;
  /** Host monotonic clock (`performance.now()`) when the notification arrived, milliseconds. */
  arrivalMs: number;
}

/** Normalized position and raw electrode counts. */
export interface TouchFrame {
  tDevUs: number;
  /** Frame time on the host clock, milliseconds on the `Date.now()` scale. */
  tHostMs: number;
  active: boolean;
  /** 0..1 along the strip, or null when nothing is touching. */
  position: number | null;
  /** Raw difference counts, physical left to right. */
  sensors: number[];
  bootId: string | null;
  calibrationId: number;
  arrivalMs: number;
}

/** One device log line (diagnostic tier). */
export interface LogMessage {
  /** 0 debug, 1 info, 2 warning, 3 error. */
  level: number;
  tMs: number;
  text: string;
}

/** Exponential reconnect delays. */
export interface ReconnectPolicy {
  initialBackoffMs: number;
  maxBackoffMs: number;
  /** Null retries forever. */
  maxAttempts: number | null;
}

export const DEFAULT_RECONNECT: Readonly<ReconnectPolicy> = {
  initialBackoffMs: 500,
  maxBackoffMs: 10_000,
  maxAttempts: null,
};

export type ConnectionEvent =
  | { type: 'connected'; serial: string }
  | { type: 'disconnected'; reason: string }
  | { type: 'reconnecting'; attempt: number }
  | { type: 'failed'; error: Error };

/** One round trip of a clock calibration. Host times are `performance.now()` milliseconds. */
export interface ClockProbe {
  /** Host time when the command was written. */
  hostSentMs: number;
  /** Host time when the reply arrived. */
  hostReceivedMs: number;
  /** Device time when the command arrived. */
  devReceivedUs: number;
  /** Device time just before the reply was queued. */
  devSentUs: number;
  bootId: string | null;
  /** The probe the calibration was taken from: the one with the least delay. */
  selected?: boolean;
}

/**
 * Calibration estimate; uncertainty is not a measured accuracy guarantee.
 *
 * `offsetUs` is device time minus host monotonic time at the midpoint of the
 * selected probe. Host monotonic milliseconds are
 * `slope * deviceMs + interceptMs`; `tHostMs` adds `wallDeltaMs`, fixed when
 * the session was created so that wall-clock steps do not move samples.
 */
export interface ClockSync {
  offsetUs: number;
  rttUs: number;
  method: 'four_timestamp';
  bootId: string | null;
  calibrationId: number;
  slope: number;
  interceptMs: number;
  wallDeltaMs: number;
  /** `performance.now()` when the calibration was taken. */
  calibratedAtMs: number;
  uncertaintyUs: number;
  /** Measured drift, or null until calibrations span long enough to fit one. */
  driftPpm: number | null;
  probes: ClockProbe[];
}

/** State of the device-to-host clock mapping. */
export interface ClockSnapshot {
  state: 'unsynced' | 'syncing' | 'synced' | 'stale';
  bootId: string | null;
  /** Milliseconds since the last calibration, or null without one. */
  ageMs: number | null;
  /** Why the last calibration attempt failed, or null. */
  error: string | null;
  /** The last calibration, or null without one. */
  calibration: ClockSync | null;
  /** The calibration's uncertainty grown by its age, or null without one. */
  uncertaintyUs: number | null;
}

export type CommandBody =
  | { kind: 'startStream' }
  | { kind: 'stopStream' }
  | { kind: 'getDeviceStatus' }
  | { kind: 'getDeviceTime' }
  | { kind: 'setImuConfig'; config: ImuConfig }
  | { kind: 'setStreamProfile'; profile: StreamProfile; custom?: CustomProfile }
  | { kind: 'setDeviceName'; name: string }
  | { kind: 'power'; action: PowerAction }
  | { kind: 'setPowerPolicy'; policy: PowerPolicy }
  | { kind: 'setTouchConfig'; config: TouchConfig }
  | { kind: 'recalibrateTouch' };

export type RingEvent =
  | { kind: 'ack'; reqId: number; status: number; detail: string }
  | { kind: 'log'; log: LogMessage }
  | { kind: 'profileApplied'; reqId: number; profile: StreamProfile; link: LinkParams }
  | { kind: 'timeReply'; reqId: number; tDevUs: number; tDevTxUs: number; bootId: string | null }
  | { kind: 'unknown' };
