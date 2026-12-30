// The TypeScript codec against bytes and decoded values produced by the
// Python SDK, the reference implementation (scripts/gen-fixtures.py). Any
// difference here is a wire incompatibility.
import { createHash } from 'node:crypto';

import { create, toBinary } from '@bufbuild/protobuf';
import { describe, expect, it } from 'vitest';

import { DeviceClock } from '../src/clock.js';
import { decodeEvent, decodeImu, decodeInfo, decodeStatus, decodeTouch, encodeCommand } from '../src/codec.js';
import { powerContractErrors, powerRegister } from '../src/diagnostics.js';
import { PROTO_VERSION, SCHEMA_SHA256 } from '../src/gen/meta.js';
import * as pb from '../src/gen/synoring_pb.js';
import { RingError } from '../src/index.js';
import type { CommandBody, ImuConfig } from '../src/index.js';
import { bytes, hex, read, readText } from './helpers.js';

interface Case<E> {
  label: string;
  hex: string;
  expected: E;
}
interface Golden {
  source: { arrivalMs: number };
  commands: { label: string; reqId: number; body: CommandBody; hex: string }[];
  info: Case<unknown>[];
  status: (Case<{ diagnostics: { power: unknown } }> & {
    contractErrors: string[] | null;
    registers: (number | null)[] | null;
  })[];
  imu: (Case<{ samples: unknown[] }> & {
    config: Required<ImuConfig>;
    forceBoundary: boolean;
    qvar: boolean;
    hostS: number[];
    batchHostS: number;
  })[];
  touch: (Case<unknown> & { hostS: number })[];
  events: Case<unknown>[];
}

const golden = JSON.parse(readText('./fixtures/golden.json')) as Golden;
const ARRIVAL_MS = golden.source.arrivalMs;

// Quaternions and byte strings compare as the plain arrays the fixtures hold.
const plain = (value: unknown): unknown => JSON.parse(JSON.stringify(value, (_key, v: unknown) => (v instanceof Uint8Array ? [...v] : v)));

describe('schema provenance', () => {
  it('the checked-in bindings were generated from the current proto/synoring.proto', () => {
    // If this fails, run `pnpm gen`.
    expect(SCHEMA_SHA256).toBe(createHash('sha256').update(read('../../proto/synoring.proto')).digest('hex'));
  });

  it('the bindings carry the protocol version of the schema', () => {
    expect(PROTO_VERSION).toBe(pb.ProtocolVersion.PROTO_VERSION);
    expect(readText('../../proto/synoring.proto')).toMatch(new RegExp(`\\bPROTO_VERSION\\s*=\\s*${PROTO_VERSION};`));
  });
});

describe('commands encode to the same bytes as the Python SDK', () => {
  it.each(golden.commands)('$label', (c) => {
    expect(hex(encodeCommand(c.reqId, c.body))).toBe(c.hex);
  });

  it('an empty per-electrode list is the same request as a list left out', () => {
    const config = { enterThreshold: 200, holdThreshold: 150, noiseFloor: 30, releaseMs: 60, sensitivity: 2 };
    const empty = { ...config, electrodeSensitivityOffset: [], electrodeGainPct: [] };
    expect(hex(encodeCommand(1, { kind: 'setTouchConfig', config: empty }))).toBe(
      hex(encodeCommand(1, { kind: 'setTouchConfig', config })),
    );
  });
});

describe('device info decodes like the Python SDK', () => {
  it.each(golden.info)('$label', (c) => {
    expect(decodeInfo(bytes(c.hex), 'AA:BB')).toEqual(c.expected);
  });
});

describe('device status decodes like the Python SDK', () => {
  it.each(golden.status)('$label', (c) => {
    const status = decodeStatus(bytes(c.hex));
    expect(plain(status)).toEqual(c.expected);
    const power = status.diagnostics.power;
    expect(power === null ? null : powerContractErrors(power)).toEqual(c.contractErrors);
    expect(power === null ? null : c.registers!.map((_, i) => powerRegister(power, i))).toEqual(c.registers);
  });

  it('a wake or power-off reason this SDK does not know is reported as its number', () => {
    const data = toBinary(
      pb.DeviceStatusSchema,
      create(pb.DeviceStatusSchema, {
        power: { wakeReason: 42 as pb.WakeReason, lastOffReason: 17 as pb.PowerAction, hasLastOff: true },
      }),
    );
    expect(decodeStatus(data).power).toEqual({ wakeReason: '42', lastOffReason: '17' });
  });
});

describe('IMU batches decode like the Python SDK', () => {
  it.each(golden.imu)('$label', (c) => {
    // With a zero wall-clock delta host times are on the scale of the arrival time.
    const batch = decodeImu(bytes(c.hex), c.config, new DeviceClock(0), ARRIVAL_MS, {
      forceBoundary: c.forceBoundary,
      qvar: c.qvar,
    })!;
    const { arrivalMs, tHostMs, samples, ...rest } = batch;
    expect(arrivalMs).toBe(ARRIVAL_MS);
    expect(plain({ ...rest, samples: samples.map(({ tHostMs: _host, ...sample }) => sample) })).toEqual(c.expected);
    expect(tHostMs / 1000).toBeCloseTo(c.batchHostS, 9);
    expect(samples).toHaveLength(c.hostS.length);
    samples.forEach((sample, i) => expect(sample.tHostMs / 1000).toBeCloseTo(c.hostS[i]!, 9));
  });

  it('refuses a full-scale setting it has no scale for', () => {
    const c = golden.imu[0]!;
    const decode = (config: ImuConfig) => () => decodeImu(bytes(c.hex), config, new DeviceClock(0), 0);
    expect(decode({ ...c.config, accelFsG: 3 })).toThrow(/Unsupported accelerometer full scale: 3/);
    expect(decode({ ...c.config, gyroFsDps: 0 })).toThrow(RingError);
  });

  it('refuses a batch that carries neither a sample period nor a rate', () => {
    const data = toBinary(pb.ImuBatchSchema, create(pb.ImuBatchSchema, { seq: 7, tDevUs: 7_000_000n, samples: [{ ax: 7 }] }));
    expect(() => decodeImu(data, golden.imu[0]!.config, new DeviceClock(0), 0)).toThrow(
      /neither sample_period_us nor odr_hz/,
    );
  });

  it('drops a delayed batch of a boot that was already replaced', () => {
    const clock = new DeviceClock(0);
    const batch = (bootId: bigint): Uint8Array =>
      toBinary(pb.ImuBatchSchema, create(pb.ImuBatchSchema, { odrHz: 240, tDevUs: 1000n, bootId, samples: [{}] }));
    const config = golden.imu[0]!.config;
    expect(decodeImu(batch(1n), config, clock, 10)?.bootId).toBe('0000000000000001');
    expect(decodeImu(batch(2n), config, clock, 20)?.bootId).toBe('0000000000000002');
    expect(decodeImu(batch(1n), config, clock, 30)).toBeNull();
    // A batch without a boot identity is always taken.
    expect(decodeImu(batch(0n), config, clock, 40)?.bootId).toBeNull();
  });
});

describe('touch frames decode like the Python SDK', () => {
  it.each(golden.touch)('$label', (c) => {
    const { arrivalMs, tHostMs, ...frame } = decodeTouch(bytes(c.hex), new DeviceClock(0), ARRIVAL_MS)!;
    expect(frame).toEqual(c.expected);
    expect(arrivalMs).toBe(ARRIVAL_MS);
    expect(tHostMs / 1000).toBeCloseTo(c.hostS, 9);
  });
});

describe('events decode like the Python SDK', () => {
  it.each(golden.events)('$label', (c) => {
    expect(decodeEvent(bytes(c.hex))).toEqual(c.expected);
  });

  it('an empty event is reported as unknown, not an error', () => {
    expect(decodeEvent(new Uint8Array())).toEqual({ kind: 'unknown' });
  });
});
