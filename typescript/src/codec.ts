// The only boundary between protobuf messages and the public data models.
import { create, fromBinary, toBinary } from '@bufbuild/protobuf';
import type { DescEnum } from '@bufbuild/protobuf';

import type { DeviceClock } from './clock.js';
import type {
  BootDiagnostics,
  DiagnosticEnum,
  PowerCheckpoint,
  PowerDiagnostics,
  SupplyMonitor,
} from './diagnostics.js';
import { RingError } from './errors.js';
import * as pb from './gen/synoring_pb.js';
import { decodeOrientation } from './orientation.js';
import type { Quaternion } from './orientation.js';
import { formatProtocolVersion } from './version.js';
import type {
  CommandBody,
  DeviceInfo,
  DeviceStatus,
  ImuBatch,
  ImuConfig,
  ImuSample,
  RingEvent,
  SensorInfo,
  StreamProfile,
  TouchFrame,
} from './types.js';

/** Physical value of one raw count, by configured full scale. */
export const ACCEL_SCALE_G: Readonly<Record<number, number>> = { 2: 0.000061, 4: 0.000122, 8: 0.000244, 16: 0.000488 };
export const GYRO_SCALE_DPS: Readonly<Record<number, number>> = { 250: 0.00875, 500: 0.0175, 1000: 0.035, 2000: 0.07 };
/** Raw counts of `ImuSample.qvar` per millivolt at the electrode (typical). */
export const QVAR_LSB_PER_MV = 78;

/** Wire boot identity as the 16-digit hex string used by the models; null for zero (none reported). */
export function bootIdHex(id: bigint): string | null {
  return id ? id.toString(16).padStart(16, '0') : null;
}

const sensor = (s: pb.SensorInfo | undefined): SensorInfo => ({
  model: s?.model ?? '',
  id: s?.id ?? 0,
  present: s?.present ?? false,
  electrodes: s?.electrodes ?? 0,
});

/** Decode the INFO characteristic. `address` is the platform's identifier of the device. */
export function decodeInfo(data: Uint8Array, address = ''): DeviceInfo {
  const p = fromBinary(pb.DeviceInfoSchema, data);
  const c = p.caps;
  return {
    serial: p.serial,
    model: p.model,
    hwRevision: p.hwRevision,
    fwVersion: p.fwVersion,
    protoVersion: p.protoVersion,
    protocol: formatProtocolVersion(p.protoVersion),
    address,
    name: p.name,
    imu: sensor(p.imu),
    touch: sensor(p.touch),
    capabilities: {
      odrHz: [...(c?.odrHz ?? [])],
      accelFsG: [...(c?.accelFsG ?? [])],
      gyroFsDps: [...(c?.gyroFsDps ?? [])],
      batchSize: [c?.batchMin ?? 0, c?.batchMax ?? 0],
      profiles: (c?.profiles ?? []).map((v) => v as number as StreamProfile),
      ota: c?.ota ?? false,
      power: {
        hardResetOnBattery: c?.hardResetOnBattery ?? false,
        shipOnBattery: c?.shipOnBattery ?? false,
      },
      orientation: c?.orientation ?? false,
      orientationMaxHz: c?.orientationMaxHz ?? 0,
      qvar: c?.qvar ?? false,
    },
    bootId: bootIdHex(p.bootId),
  };
}

/** Name of an enum value without its prefix; a value this schema does not know is its number as text. */
function enumName(schema: DescEnum, value: number, prefix: string): string {
  const name = schema.value[value]?.name;
  if (name === undefined) return String(value);
  return name.startsWith(prefix) ? name.slice(prefix.length) : name;
}

const diagnosticEnum = (schema: DescEnum, code: number): DiagnosticEnum => ({
  code,
  name: schema.value[code]?.name ?? null,
});

function powerCheckpoint(p: pb.PowerCheckpoint): PowerCheckpoint {
  return {
    bootId: bootIdHex(p.bootId),
    checkpointSeq: p.checkpointSeq,
    tDevUs: Number(p.tDevUs),
    kind: diagnosticEnum(pb.PowerCheckpointKindSchema, p.kind),
    powerAction: diagnosticEnum(pb.DiagnosticPowerActionSchema, p.powerAction),
    actionOutcome: diagnosticEnum(pb.PowerActionOutcomeSchema, p.actionOutcome),
    actionError: p.actionError,
    source: diagnosticEnum(pb.PowerCheckpointSourceSchema, p.source),
  };
}

function bootDiagnostics(p: pb.BootDiagnostics): BootDiagnostics {
  return {
    resetreasRaw: p.resetreasRaw,
    resetreasValid: p.resetreasValid,
    gpioLatchP0: p.gpioLatchP0,
    gpioLatchP1: p.gpioLatchP1,
    gpioLatchValidMask: p.gpioLatchValidMask,
    captureStage: diagnosticEnum(pb.BootCaptureStageSchema, p.captureStage),
    previousCheckpoint: p.previousCheckpoint ? powerCheckpoint(p.previousCheckpoint) : null,
  };
}

function powerDiagnostics(p: pb.PowerDiagnostics): PowerDiagnostics {
  return {
    schemaVersion: p.schemaVersion,
    sampleSeq: p.sampleSeq,
    tDevUs: Number(p.tDevUs),
    // Malformed input is kept as it came (an empty FULL block, a non-empty
    // OMITTED one); powerContractErrors() reports it.
    rawRegisters:
      p.rawRegisters.length || p.rawPresence === pb.PowerRawPresence.POWER_RAW_FULL ? p.rawRegisters.slice() : null,
    registerValidMask: p.registerValidMask,
    ioError: p.ioError,
    ioErrorCount: p.ioErrorCount,
    flagsSinceBoot: p.flagsSinceBoot,
    historyComplete: p.historyComplete,
    inputState: diagnosticEnum(pb.PowerInputStateSchema, p.inputState),
    chargeState: diagnosticEnum(pb.PowerChargeStateSchema, p.chargeState),
    reasonMask: p.reasonMask,
    transitionSeq: p.transitionSeq,
    boot: p.boot ? bootDiagnostics(p.boot) : null,
    tDevEndUs: Number(p.tDevEndUs),
    rawPresence: diagnosticEnum(pb.PowerRawPresenceSchema, p.rawPresence),
  };
}

/** Decode the STATUS characteristic or one of its notifications. */
export function decodeStatus(data: Uint8Array): DeviceStatus {
  const p = fromBinary(pb.DeviceStatusSchema, data);
  const m = p.supplyMonitor;
  const supply: SupplyMonitor = {
    low: m && (m.low || m.supplyValid || m.pmicValid) ? m.low : null,
    supplyMv: m?.supplyValid ? m.supplyMv : null,
    pmicUvlo: m?.pmicValid ? m.pmicUvlo : null,
    warningSources: m?.warningSources ?? 0,
  };
  const power = p.power;
  const t = p.touchConfig;
  return {
    battery: {
      // On the wire 0 means "no estimate"; an empty cell reports 1.
      percent: p.batteryPct || null,
      charging: p.charging,
      vinPresent: p.vinPresent,
      chargeDone: p.chargeDone,
    },
    uptimeMs: Number(p.uptimeMs),
    streaming: p.streaming,
    imuConfig: {
      odrHz: p.odrHz,
      accelFsG: p.accelFsG,
      gyroFsDps: p.gyroFsDps,
      batchSize: p.batchSize,
      orientation: p.orientation,
    },
    profile: p.profile as number as StreamProfile,
    link: { connIntervalMs: p.connIntervalUs / 1000, latency: p.connLatency, phy: p.phy },
    power: {
      wakeReason: enumName(pb.WakeReasonSchema, power?.wakeReason ?? 0, 'WAKE_'),
      lastOffReason: power?.hasLastOff ? enumName(pb.PowerActionSchema, power.lastOffReason, 'POWER_') : null,
    },
    drops: p.drops,
    touchConfig: t
      ? {
          enterThreshold: t.enterThreshold,
          holdThreshold: t.holdThreshold,
          noiseFloor: t.noiseFloor,
          releaseMs: t.releaseMs,
          sensitivity: t.sensitivity,
          electrodeSensitivityOffset: [...t.electrodeSensitivityOffset],
          electrodeGainPct: [...t.electrodeGainPct],
        }
      : null,
    bootId: bootIdHex(p.bootId),
    diagnostics: {
      supply,
      power: p.powerDiagnostics ? powerDiagnostics(p.powerDiagnostics) : null,
    },
  };
}

/**
 * Sample spacing of a batch in device microseconds (may be fractional):
 * `sample_period_us` when the batch carries it, otherwise `1e6 / odr_hz`.
 */
export function samplePeriodUs(p: pb.ImuBatch): number {
  if (p.samplePeriodUs !== 0) {
    if (!Number.isFinite(p.samplePeriodUs)) throw new RingError('ImuBatch sample_period_us is not a finite number');
    return p.samplePeriodUs;
  }
  if (!p.odrHz) throw new RingError('ImuBatch carries neither sample_period_us nor odr_hz');
  return 1e6 / p.odrHz;
}

/** Round to the nearest integer, ties to the even one, so that every SDK produces the same timestamps. */
function roundHalfEven(x: number): number {
  const r = Math.round(x);
  return Math.abs(x % 1) === 0.5 && r % 2 !== 0 ? r - 1 : r;
}

function scale(table: Readonly<Record<number, number>>, fullScale: number, what: string): number {
  const value = table[fullScale];
  if (value === undefined) throw new RingError(`Unsupported ${what} full scale: ${fullScale}`);
  return value;
}

/** One sample of a clock-free decode. `tDevUs` is exact over the whole 64-bit range. */
export interface RawImuSample {
  tDevUs: bigint;
  accelG: [number, number, number];
  gyroDps: [number, number, number];
  orientation: Quaternion | null;
  qvarMv: number;
}

/**
 * Clock-free decode of a parsed `ImuBatch`.
 *
 * Sample `i` is stamped `t_dev_us + round(i * period)`, where `period` is
 * `sample_period_us` or, when that is zero, `1e6 / odr_hz`; `round` is
 * round-half-to-even on the double-precision product. `qvarMv` is
 * `qvar / 78` whatever the ring's capabilities are; the caller decides
 * whether the ring has a Qvar electrode.
 */
export function imuSamples(p: pb.ImuBatch, accelFsG: number, gyroFsDps: number): RawImuSample[] {
  const accel = scale(ACCEL_SCALE_G, accelFsG, 'accelerometer');
  const gyro = scale(GYRO_SCALE_DPS, gyroFsDps, 'gyroscope');
  const period = samplePeriodUs(p);
  const orientations = decodeOrientation(p.orientation, p.samples.length);
  return p.samples.map((s, i) => ({
    tDevUs: p.tDevUs + BigInt(roundHalfEven(i * period)),
    accelG: [s.ax * accel, s.ay * accel, s.az * accel],
    gyroDps: [s.gx * gyro, s.gy * gyro, s.gz * gyro],
    orientation: orientations[i] ?? null,
    qvarMv: s.qvar / QVAR_LSB_PER_MV,
  }));
}

export interface DecodeImuOptions {
  /** Mark the batch as a stream boundary whatever the ring says (first batch after a reconnect). */
  forceBoundary?: boolean;
  /** The ring's `capabilities.qvar`: without the electrode, samples carry `qvarMv: null`. */
  qvar?: boolean;
}

/**
 * Decode an IMU notification. `config` supplies the full scales the counts
 * are converted with (the ring's current `status.imuConfig`); `arrivalMs` is
 * `performance.now()` at arrival.
 *
 * Returns null for a delayed packet of a boot that the clock has already
 * seen replaced.
 */
export function decodeImu(
  data: Uint8Array,
  config: ImuConfig,
  clock: DeviceClock,
  arrivalMs: number,
  options: DecodeImuOptions = {},
): ImuBatch | null {
  const p = fromBinary(pb.ImuBatchSchema, data);
  const bootId = bootIdHex(p.bootId);
  if (!clock.setBoot(bootId)) return null;
  const raw = imuSamples(p, config.accelFsG, config.gyroFsDps);
  const tDevUs = Number(p.tDevUs);
  // Anchor passive synchronization to the newest sample; batching delay is known.
  clock.observe(tDevUs + roundHalfEven((raw.length - 1) * samplePeriodUs(p)), arrivalMs);
  const samples: ImuSample[] = raw.map((s) => {
    const t = Number(s.tDevUs);
    return {
      tDevUs: t,
      tHostMs: clock.map(t),
      accelG: s.accelG,
      gyroDps: s.gyroDps,
      orientation: s.orientation,
      qvarMv: options.qvar ? s.qvarMv : null,
    };
  });
  return {
    tDevUs,
    tHostMs: samples[0]?.tHostMs ?? clock.map(tDevUs),
    seq: p.seq,
    odrHz: p.odrHz,
    streamBoundary: p.streamBoundary || (options.forceBoundary ?? false),
    samples,
    bootId,
    calibrationId: clock.calibration?.calibrationId ?? 0,
    arrivalMs,
  };
}

/** Normalized 0..1 position of a parsed `TouchFrame`, null when not touched. */
export function touchPosition(p: pb.TouchFrame): number | null {
  return p.active && p.position >= 0 ? p.position / 1000 : null;
}

/** Decode a touch notification; null for a delayed packet of a replaced boot. */
export function decodeTouch(data: Uint8Array, clock: DeviceClock, arrivalMs: number): TouchFrame | null {
  const p = fromBinary(pb.TouchFrameSchema, data);
  const bootId = bootIdHex(p.bootId);
  if (!clock.setBoot(bootId)) return null;
  const tDevUs = Number(p.tDevUs);
  clock.observe(tDevUs, arrivalMs);
  return {
    tDevUs,
    tHostMs: clock.map(tDevUs),
    active: p.active,
    position: touchPosition(p),
    sensors: [...p.sensors],
    bootId,
    calibrationId: clock.calibration?.calibrationId ?? 0,
    arrivalMs,
  };
}

/** Decode a notification of the EVENT characteristic. */
export function decodeEvent(data: Uint8Array): RingEvent {
  const e = fromBinary(pb.EventSchema, data).event;
  switch (e.case) {
    case 'ack':
      return { kind: 'ack', reqId: e.value.reqId, status: e.value.status, detail: e.value.detail };
    case 'log':
      return { kind: 'log', log: { level: e.value.level, tMs: Number(e.value.tMs), text: e.value.text } };
    case 'profileApplied':
      return {
        kind: 'profileApplied',
        reqId: e.value.reqId,
        profile: e.value.profile as number as StreamProfile,
        // ci_actual is in 1.25 ms units.
        link: { connIntervalMs: e.value.ciActual * 1.25, latency: e.value.latencyActual, phy: e.value.phyActual },
      };
    case 'timeReply':
      return {
        kind: 'timeReply',
        reqId: e.value.reqId,
        tDevUs: Number(e.value.tDevUs),
        tDevTxUs: Number(e.value.tDevTxUs),
        bootId: bootIdHex(e.value.bootId),
      };
    default:
      return { kind: 'unknown' };
  }
}

function commandCase(body: CommandBody): pb.Command['cmd'] {
  switch (body.kind) {
    case 'startStream':
      return { case: 'startStream', value: create(pb.StartStreamSchema) };
    case 'stopStream':
      return { case: 'stopStream', value: create(pb.StopStreamSchema) };
    case 'getDeviceStatus':
      return { case: 'getDeviceStatus', value: create(pb.GetDeviceStatusSchema) };
    case 'getDeviceTime':
      return { case: 'getDeviceTime', value: create(pb.GetDeviceTimeSchema) };
    case 'setImuConfig':
      return {
        case: 'setImuConfig',
        value: create(pb.SetImuConfigSchema, {
          odrHz: body.config.odrHz,
          accelFsG: body.config.accelFsG,
          gyroFsDps: body.config.gyroFsDps,
          batchSize: body.config.batchSize,
          orientation: body.config.orientation ?? false,
        }),
      };
    case 'setStreamProfile': {
      const c = body.custom;
      return {
        case: 'setStreamProfile',
        value: create(pb.SetStreamProfileSchema, {
          profile: body.profile as number as pb.StreamProfile,
          ...(c
            ? {
                custom: {
                  batchSize: c.batchSize,
                  ciMin: c.ciMin,
                  ciMax: c.ciMax,
                  latency: c.latency,
                  phy: c.phy,
                  onTxFull: c.onTxFull,
                  bufferMs: c.bufferMs,
                  motionGateDps: c.motionGateDps,
                },
              }
            : {}),
        }),
      };
    }
    case 'setDeviceName':
      return { case: 'setDeviceName', value: create(pb.SetDeviceNameSchema, { name: body.name }) };
    case 'power':
      return {
        case: 'power',
        value: create(pb.PowerCommandSchema, { action: body.action as number as pb.PowerAction }),
      };
    case 'setPowerPolicy':
      return {
        case: 'setPowerPolicy',
        value: create(pb.SetPowerPolicySchema, {
          idleTimeoutS: body.policy.idleTimeoutS,
          wakeOnTouch: body.policy.wakeOnTouch,
          wakeOnMotion: body.policy.wakeOnMotion,
          lowBatteryStandby: body.policy.lowBatteryStandby,
        }),
      };
    case 'setTouchConfig':
      return {
        case: 'setTouchConfig',
        value: create(pb.TouchConfigSchema, {
          enterThreshold: body.config.enterThreshold,
          holdThreshold: body.config.holdThreshold,
          noiseFloor: body.config.noiseFloor,
          releaseMs: body.config.releaseMs,
          sensitivity: body.config.sensitivity,
          // An empty list tells the ring to keep what it has.
          electrodeSensitivityOffset: [...(body.config.electrodeSensitivityOffset ?? [])],
          electrodeGainPct: [...(body.config.electrodeGainPct ?? [])],
        }),
      };
    case 'recalibrateTouch':
      return { case: 'recalibrateTouch', value: create(pb.RecalibrateTouchSchema) };
  }
}

/** Encode one command. `reqId` should be non-zero: zero marks events the ring sends on its own. */
export function encodeCommand(reqId: number, body: CommandBody): Uint8Array {
  return toBinary(pb.CommandSchema, create(pb.CommandSchema, { reqId, cmd: commandCase(body) }));
}
