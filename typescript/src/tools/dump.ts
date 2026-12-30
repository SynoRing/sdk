// Decode raw notification payloads to canonical JSON lines.
//
// Used to check that every SDK decodes the wire format identically. The
// command-line form is `synosdk-dump`:
//
//     synosdk-dump --accel-fs 4 --gyro-fs 2000 < frames.txt
//
// Input, one frame per line: `<channel> <hex>` where channel is `imu` or
// `touch` and hex is one notification payload (no hex at all is an empty
// payload). Blank lines and lines starting with `#` are skipped.
//
// Output, one JSON object per line, keys in this order, no spaces:
//
//     {"ch":"imu","seq":N,"i":k,"t_dev_us":T,"a":[ax,ay,az],"g":[gx,gy,gz],"q":[w,x,y,z],"qvar_mv":V}
//     {"ch":"touch","t_dev_us":T,"active":true,"position":0.500000,"sensors":[..]}
//
// An IMU frame gives one line per sample (`i` is the index in the batch); `a`
// is in g, `g` in degrees/s, `q` is null without orientation, `qvar_mv` is
// the Qvar count over 78 (0 when the sample carries none), and `position` is
// null when not touched. Floats have exactly 6 decimals.
import { fromBinary } from '@bufbuild/protobuf';

import { ACCEL_SCALE_G, GYRO_SCALE_DPS, imuSamples, touchPosition } from '../codec.js';
import * as pb from '../gen/synoring_pb.js';

/**
 * A float with exactly six decimals, rounded from its exact binary value with
 * ties to even: the same text as printf("%.6f") gives.
 */
export function fixed6(value: number): string {
  if (!Number.isFinite(value)) throw new RangeError(`Cannot format ${value}`);
  const magnitude = Math.abs(value);
  // toFixed also rounds the exact value, but sends ties away from zero. A
  // double is a tie at six decimals only when it is an odd multiple of 1/128.
  const steps = magnitude * 128;
  if (magnitude < 2 ** 32 && Number.isInteger(steps) && steps % 2 === 1) {
    const scaled = magnitude * 1e6; // n + 0.5, exact
    const below = Math.floor(scaled);
    const digits = String(below % 2 === 0 ? below : below + 1).padStart(7, '0');
    const sign = value < 0 || Object.is(value, -0) ? '-' : '';
    return `${sign}${digits.slice(0, -6)}.${digits.slice(-6)}`;
  }
  return Object.is(value, -0) ? '-0.000000' : value.toFixed(6);
}

const floats = (values: readonly number[]): string => `[${values.map(fixed6).join(',')}]`;

/** The output lines for one raw notification payload. */
export function dumpFrame(channel: string, payload: Uint8Array, accelFsG = 4, gyroFsDps = 2000): string[] {
  if (channel === 'imu') {
    const p = fromBinary(pb.ImuBatchSchema, payload);
    return imuSamples(p, accelFsG, gyroFsDps).map(
      (s, i) =>
        `{"ch":"imu","seq":${p.seq},"i":${i},"t_dev_us":${s.tDevUs},` +
        `"a":${floats(s.accelG)},"g":${floats(s.gyroDps)},` +
        `"q":${s.orientation ? floats(s.orientation.toArray()) : 'null'},"qvar_mv":${fixed6(s.qvarMv)}}`,
    );
  }
  if (channel === 'touch') {
    const p = fromBinary(pb.TouchFrameSchema, payload);
    const position = touchPosition(p);
    return [
      `{"ch":"touch","t_dev_us":${p.tDevUs},"active":${p.active ? 'true' : 'false'},` +
        `"position":${position === null ? 'null' : fixed6(position)},"sensors":[${p.sensors.join(',')}]}`,
    ];
  }
  throw new RangeError(`unknown channel '${channel}' (expected imu or touch)`);
}

/** The output lines for one input line (none for blanks and comments). */
export function dumpLine(line: string, accelFsG = 4, gyroFsDps = 2000): string[] {
  const text = line.trim();
  if (!text || text.startsWith('#')) return [];
  const [, channel = '', digits = ''] = /^(\S+)(?:\s+(.*))?$/.exec(text) ?? [];
  if (digits.length % 2 || /[^0-9a-fA-F]/.test(digits)) {
    throw new RangeError('payload is not an even number of hex digits');
  }
  const payload = new Uint8Array(digits.length / 2);
  for (let i = 0; i < payload.length; i += 1) payload[i] = parseInt(digits.slice(2 * i, 2 * i + 2), 16);
  return dumpFrame(channel, payload, accelFsG, gyroFsDps);
}

export interface DumpResult {
  /** Output lines, in input order. */
  lines: string[];
  /** One message per input line that could not be decoded: `line N: reason`. Those lines are skipped. */
  errors: string[];
}

/** Decode a whole input text. Lines that cannot be decoded are reported and skipped. */
export function dumpText(text: string, accelFsG = 4, gyroFsDps = 2000): DumpResult {
  const lines: string[] = [];
  const errors: string[] = [];
  const input = text.split(/\r?\n/);
  if (input[input.length - 1] === '') input.pop();
  input.forEach((line, index) => {
    try {
      lines.push(...dumpLine(line, accelFsG, gyroFsDps));
    } catch (error) {
      errors.push(`line ${index + 1}: ${error instanceof Error ? error.message : String(error)}`);
    }
  });
  return { lines, errors };
}

const USAGE = `usage: synosdk-dump [--accel-fs {2,4,8,16}] [--gyro-fs {250,500,1000,2000}] < frames.txt

Decode '<channel> <hex>' lines from stdin to canonical JSON lines.

  --accel-fs N   accelerometer full scale in g (default: 4)
  --gyro-fs N    gyroscope full scale in degrees/s (default: 2000)
`;

export interface DumpRun {
  /** Process exit status: 0, 1 when a line could not be decoded, 2 for bad arguments. */
  code: number;
  stdout: string;
  stderr: string;
}

/**
 * The command-line tool as a function: `args` are the arguments after the
 * program name, `input` is all of standard input.
 */
export function runDump(args: readonly string[], input: string): DumpRun {
  const usageError = (message: string): DumpRun => ({ code: 2, stdout: '', stderr: `synosdk-dump: ${message}\n${USAGE}` });
  let accelFsG = 4;
  let gyroFsDps = 2000;
  for (let i = 0; i < args.length; i += 1) {
    const arg = args[i]!;
    if (arg === '-h' || arg === '--help') return { code: 0, stdout: USAGE, stderr: '' };
    const equals = arg.indexOf('=');
    const name = equals < 0 ? arg : arg.slice(0, equals);
    if (name !== '--accel-fs' && name !== '--gyro-fs') return usageError(`unknown argument ${arg}`);
    const text = equals < 0 ? args[(i += 1)] : arg.slice(equals + 1);
    const value = Number(text);
    const table = name === '--accel-fs' ? ACCEL_SCALE_G : GYRO_SCALE_DPS;
    if (text === undefined || text === '' || !Object.keys(table).includes(String(value))) {
      return usageError(`${name}: choose from ${Object.keys(table).join(', ')}`);
    }
    if (name === '--accel-fs') accelFsG = value;
    else gyroFsDps = value;
  }
  const { lines, errors } = dumpText(input, accelFsG, gyroFsDps);
  return {
    code: errors.length ? 1 : 0,
    stdout: lines.map((line) => `${line}\n`).join(''),
    stderr: errors.map((error) => `${error}\n`).join(''),
  };
}
