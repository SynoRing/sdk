// The frame-dump tool against the decode vectors every SDK in this
// repository shares (../conformance/decode): same bytes in, same text out.
import { create, toBinary } from '@bufbuild/protobuf';
import { describe, expect, it } from 'vitest';

import { DeviceClock } from '../src/clock.js';
import { decodeImu } from '../src/codec.js';
import * as pb from '../src/gen/synoring_pb.js';
import { DEFAULT_IMU_CONFIG } from '../src/index.js';
import { dumpFrame, dumpLine, dumpText, fixed6, runDump } from '../src/tools/dump.js';
import { hex, readText } from './helpers.js';

const DATA = '../../conformance/decode';
const VECTORS: [name: string, lines: number][] = [
  ['edge', 43],
  ['generated', 1680],
];

const run = (text: string, ...args: string[]) => runDump(args, text);
const imuLine = (batch: Parameters<typeof create<typeof pb.ImuBatchSchema>>[1]): string =>
  `imu ${hex(toBinary(pb.ImuBatchSchema, create(pb.ImuBatchSchema, batch)))}\n`;
const touchLine = (frame: Parameters<typeof create<typeof pb.TouchFrameSchema>>[1]): string =>
  `touch ${hex(toBinary(pb.TouchFrameSchema, create(pb.TouchFrameSchema, frame)))}\n`;

describe('shared decode vectors', () => {
  it.each(VECTORS)('%s.txt decodes to %s.expected.jsonl byte for byte', (name, count) => {
    const result = run(readText(`${DATA}/${name}.txt`), '--accel-fs', '4', '--gyro-fs', '2000');
    expect(result.code).toBe(0);
    expect(result.stderr).toBe('');
    const expected = readText(`${DATA}/${name}.expected.jsonl`);
    // Line by line first: a difference then names the line.
    const lines = result.stdout.split('\n');
    const expectedLines = expected.split('\n');
    lines.forEach((line, i) => expect(line, `${name}.expected.jsonl line ${i + 1}`).toBe(expectedLines[i]));
    expect(result.stdout).toBe(expected);
    expect(lines).toHaveLength(count + 1); // The output ends with a line break.
  });

  it('full scales default to 4 g and 2000 degrees/s', () => {
    const text = readText(`${DATA}/edge.txt`);
    expect(run(text).stdout).toBe(readText(`${DATA}/edge.expected.jsonl`));
  });

  it('a bad line is reported, the rest is still decoded, and the exit status is 1', () => {
    const result = run(`${readText(`${DATA}/edge.txt`)}imu zz\n`);
    expect(result.code).toBe(1);
    expect(result.stdout).toBe(readText(`${DATA}/edge.expected.jsonl`));
    expect(result.stderr).toContain('payload is not an even number of hex digits');
  });
});

describe('line formats', () => {
  it('IMU: key order, six decimals, no spaces', () => {
    const orientation = new Uint8Array(6);
    new DataView(orientation.buffer).setInt16(4, 32767, true);
    const { code, stdout } = run(
      imuLine({ odrHz: 240, seq: 9, tDevUs: 1000n, samples: [{ ax: 8197, ay: -1, gz: 100, qvar: -39 }], orientation }),
    );
    expect(code).toBe(0);
    expect(stdout).toBe(
      '{"ch":"imu","seq":9,"i":0,"t_dev_us":1000,' +
        '"a":[1.000034,-0.000122,0.000000],"g":[0.000000,0.000000,7.000000],' +
        '"q":[0.000000,0.000000,0.000000,1.000000],"qvar_mv":-0.500000}\n',
    );
    expect(Object.keys(JSON.parse(stdout) as object)).toEqual(['ch', 'seq', 'i', 't_dev_us', 'a', 'g', 'q', 'qvar_mv']);
  });

  it('touch', () => {
    const text =
      touchLine({ tDevUs: 77n, active: true, position: 250, sensors: [1, -2, 3] }) + touchLine({ tDevUs: 78n, position: -1 });
    expect(dumpText(text)).toEqual({
      lines: [
        '{"ch":"touch","t_dev_us":77,"active":true,"position":0.250000,"sensors":[1,-2,3]}',
        '{"ch":"touch","t_dev_us":78,"active":false,"position":null,"sensors":[]}',
      ],
      errors: [],
    });
  });

  it('device times keep every digit over the whole 64-bit range', () => {
    const tDevUs = 18_446_744_073_709_000_000n;
    const { stdout } = run(imuLine({ odrHz: 240, tDevUs, samples: [{}, {}] }) + touchLine({ tDevUs }));
    const stamps = [...stdout.matchAll(/"t_dev_us":(\d+)/g)].map((m) => m[1]);
    expect(stamps).toEqual(['18446744073709000000', '18446744073709004167', '18446744073709000000']);
  });

  it('full-scale arguments select the scale', () => {
    const line = imuLine({ odrHz: 240, samples: [{ ax: 1000, gx: 1000 }] });
    const first = (result: { stdout: string }) => JSON.parse(result.stdout) as { a: number[]; g: number[] };
    expect(first(run(line))).toMatchObject({ a: [0.122, 0, 0], g: [70, 0, 0] });
    expect(first(run(line, '--accel-fs', '16', '--gyro-fs=250'))).toMatchObject({ a: [0.488, 0, 0], g: [8.75, 0, 0] });
  });

  it('bad arguments end with status 2 and the usage text', () => {
    for (const args of [['--accel-fs', '3'], ['--gyro-fs'], ['--gyro-fs='], ['--verbose'], ['--accel-fs', 'toString']]) {
      const result = run('', ...args);
      expect(result, args.join(' ')).toMatchObject({ code: 2, stdout: '' });
      expect(result.stderr).toContain('usage: synosdk-dump');
    }
    expect(run('', '--help')).toMatchObject({ code: 0, stderr: '' });
  });
});

describe('per-sample timestamps follow the codec rule', () => {
  it.each<[period: number, odr: number, expected: number[]]>([
    [4150.5, 240, [0, 4150, 8301, 12452, 16602]], // Ties round half to even.
    [0.5, 240, [0, 0, 1, 2, 2]],
    [0.0, 240, [0, 4167, 8333, 12500, 16667]], // Zero: 1e6 / odr_hz.
    [0.0, 960, [0, 1042, 2083, 3125, 4167]],
    [1041.7, 0, [0, 1042, 2083, 3125, 4167]], // The period wins over odr_hz.
  ])('period %f at %i Hz', (samplePeriodUs, odrHz, expected) => {
    const batch = create(pb.ImuBatchSchema, { odrHz, tDevUs: 5_000_000n, samplePeriodUs, samples: expected.map(() => ({})) });
    const data = toBinary(pb.ImuBatchSchema, batch);
    const lines = dumpFrame('imu', data);
    expect(lines.map((line) => (JSON.parse(line) as { t_dev_us: number }).t_dev_us - 5_000_000)).toEqual(expected);
    // The tool and the stream decoder are one implementation.
    const decoded = decodeImu(data, DEFAULT_IMU_CONFIG, new DeviceClock(0), 1000)!;
    expect(decoded.samples.map((s) => s.tDevUs - 5_000_000)).toEqual(expected);
  });

  it('a batch without any rate is rejected', () => {
    const line = imuLine({ seq: 7, tDevUs: 7_000_000n, samples: [{ ax: 7 }] });
    const result = run(line);
    expect(result).toMatchObject({ code: 1, stdout: '' });
    expect(result.stderr).toContain('line 1: ImuBatch carries neither');
  });
});

describe('input lines', () => {
  it('comments and blank lines are skipped', () => {
    expect(run('\n# comment\n   \n')).toEqual({ code: 0, stdout: '', stderr: '' });
    expect(dumpLine('  # indented comment')).toEqual([]);
  });

  it.each(['imu', 'imu zz', 'imu 0', 'audio 00', 'imu 00 11', 'imu ff'])('"%s" is an error', (bad) => {
    const result = run(`${bad}\n`);
    expect(result).toMatchObject({ code: 1, stdout: '' });
    expect(result.stderr).toMatch(/^line 1: /);
  });

  it('no hex is an empty payload: a valid, all-default touch frame', () => {
    const empty = '{"ch":"touch","t_dev_us":0,"active":false,"position":null,"sensors":[]}\n';
    expect(run('touch\n')).toEqual({ code: 0, stdout: empty, stderr: '' });
    expect(run('touch   \n')).toEqual({ code: 0, stdout: empty, stderr: '' });
  });

  it('a bad line is skipped and the lines after it are decoded; line breaks may be CRLF', () => {
    const good = touchLine({ tDevUs: 5n }).trim();
    const result = dumpText(`${good}\r\nimu zz\r\n\r\n${good}\r\n`);
    expect(result.lines).toHaveLength(2);
    expect(result.errors).toHaveLength(1);
    expect(result.errors[0]).toMatch(/^line 2: /);
  });
});

describe('six-decimal formatting', () => {
  it('rounds the exact binary value, ties to even, like printf("%.6f")', () => {
    expect(fixed6(0)).toBe('0.000000');
    expect(fixed6(-0)).toBe('-0.000000');
    expect(fixed6(1.0000005)).toBe('1.000001'); // The double is above the midpoint.
    expect(fixed6(0.0000005)).toBe('0.000000'); // The double is below the midpoint.
    expect(fixed6(0.1234565)).toBe('0.123456');
    expect(fixed6(-1e-7)).toBe('-0.000000');
    // Exact ties are the odd multiples of 1/128.
    expect(fixed6(1 / 128)).toBe('0.007812');
    expect(fixed6(3 / 128)).toBe('0.023438');
    expect(fixed6(-1 / 128)).toBe('-0.007812');
    expect(fixed6(5 / 128)).toBe('0.039062');
    expect(fixed6(255 / 128)).toBe('1.992188');
    expect(fixed6(-2293.76)).toBe('-2293.760000');
    expect(fixed6(420.1025641025641)).toBe('420.102564');
    expect(() => fixed6(Number.NaN)).toThrow(RangeError);
  });
});
