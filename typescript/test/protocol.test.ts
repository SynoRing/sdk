// Protocol constants, version numbers as text, and the version check.
import { describe, expect, it } from 'vitest';

import {
  MAX_PROTO_VERSION,
  MIN_PROTO_VERSION,
  PROTOCOL_VERSION,
  PROTO_VERSION,
  ProtocolMismatch,
  RING_UUIDS,
  RingError,
  SERVICE_UUID,
  VERSION,
  checkProtocolVersion,
  formatProtocolRange,
  formatProtocolVersion,
} from '../src/index.js';
import { readText } from './helpers.js';

describe('protocol version', () => {
  it('is major * 10000 + minor * 100 + patch on the wire', () => {
    expect(formatProtocolVersion(100)).toBe('0.1.0');
    expect(formatProtocolVersion(101)).toBe('0.1.1');
    expect(formatProtocolVersion(199)).toBe('0.1.99');
    expect(formatProtocolVersion(200)).toBe('0.2.0');
    expect(formatProtocolVersion(10203)).toBe('1.2.3');
    expect(formatProtocolVersion(0)).toBe('0.0.0');
  });

  it('ranges read as a patch wildcard where they are one', () => {
    expect(formatProtocolRange(100, 199)).toBe('0.1.x');
    expect(formatProtocolRange(10200, 10299)).toBe('1.2.x');
    expect(formatProtocolRange(101, 101)).toBe('0.1.1');
    expect(formatProtocolRange(100, 250)).toBe('0.1.0 to 0.2.50');
  });

  it('this SDK is built for 0.1.1 and accepts every 0.1.x', () => {
    expect(PROTO_VERSION).toBe(101);
    expect(PROTOCOL_VERSION).toBe('0.1.1');
    expect([MIN_PROTO_VERSION, MAX_PROTO_VERSION]).toEqual([100, 199]);
    for (const version of [100, 101, 150, 199]) expect(() => checkProtocolVersion(version)).not.toThrow();
  });

  it('an older ring is told to update its firmware', () => {
    let error: unknown;
    try {
      checkProtocolVersion(99);
    } catch (e) {
      error = e;
    }
    expect(error).toBeInstanceOf(ProtocolMismatch);
    expect(error).toBeInstanceOf(RingError);
    expect(error).toMatchObject({
      name: 'ProtocolMismatch',
      device: '0.0.99',
      supported: '0.1.x',
      deviceWire: 99,
      supportedWire: [100, 199],
      upgrade: 'firmware',
      message: 'Protocol mismatch: ring speaks protocol 0.0.99, this SDK supports 0.1.x: update the firmware.',
    });
  });

  it('a newer ring means the SDK is behind', () => {
    expect(() => checkProtocolVersion(200)).toThrow(
      'Protocol mismatch: ring speaks protocol 0.2.0, this SDK supports 0.1.x: update the SDK.',
    );
    expect(new ProtocolMismatch(10000, [100, 199]).upgrade).toBe('sdk');
    expect(new ProtocolMismatch(0, [100, 199]).upgrade).toBe('firmware');
  });
});

describe('GATT identifiers', () => {
  it('are the service and its six characteristics', () => {
    expect(SERVICE_UUID).toBe('f3a10000-5b2e-4c7d-9a6f-1e8c2d4b7a90');
    expect(RING_UUIDS).toEqual({
      service: 'f3a10000-5b2e-4c7d-9a6f-1e8c2d4b7a90',
      imu: 'f3a10001-5b2e-4c7d-9a6f-1e8c2d4b7a90',
      status: 'f3a10002-5b2e-4c7d-9a6f-1e8c2d4b7a90',
      command: 'f3a10003-5b2e-4c7d-9a6f-1e8c2d4b7a90',
      event: 'f3a10004-5b2e-4c7d-9a6f-1e8c2d4b7a90',
      touch: 'f3a10005-5b2e-4c7d-9a6f-1e8c2d4b7a90',
      info: 'f3a10006-5b2e-4c7d-9a6f-1e8c2d4b7a90',
    });
  });
});

describe('package', () => {
  it('exports its own version', () => {
    const manifest = JSON.parse(readText('../package.json')) as { version: string };
    expect(VERSION).toBe(manifest.version);
  });
});
