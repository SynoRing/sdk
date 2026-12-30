// Quaternion math, the wire encoding of orientation, and SDK-side zeroing.
import { describe, expect, it } from 'vitest';

import { Quaternion, Tare } from '../src/index.js';
import { decodeOrientation } from '../src/orientation.js';

const about = (axis: [number, number, number], degrees: number): Quaternion => {
  const half = (degrees * Math.PI) / 360;
  const s = Math.sin(half);
  return new Quaternion(Math.cos(half), axis[0] * s, axis[1] * s, axis[2] * s);
};
const close = (actual: readonly number[], expected: readonly number[], digits = 9): void => {
  expect(actual).toHaveLength(expected.length);
  actual.forEach((value, i) => expect(value).toBeCloseTo(expected[i]!, digits));
};
const packed = (...xyz: [number, number, number][]): Uint8Array => {
  const data = new Uint8Array(6 * xyz.length);
  const view = new DataView(data.buffer);
  xyz.forEach((q, i) => q.forEach((value, k) => view.setInt16(6 * i + 2 * k, value, true)));
  return data;
};

describe('quaternion', () => {
  it('defaults to the identity and serializes as [w, x, y, z]', () => {
    expect(new Quaternion().toArray()).toEqual([1, 0, 0, 0]);
    expect(Quaternion.IDENTITY.toArray()).toEqual([1, 0, 0, 0]);
    expect(JSON.stringify({ q: new Quaternion(0.5, -0.5, 0.5, 0.5) })).toBe('{"q":[0.5,-0.5,0.5,0.5]}');
  });

  it('rotates vectors from the sensor frame into the reference frame', () => {
    close(about([0, 0, 1], 90).rotate([1, 0, 0]), [0, 1, 0]);
    close(about([1, 0, 0], 90).rotate([0, 1, 0]), [0, 0, 1]);
    close(about([0, 1, 0], 90).rotate([0, 0, 1]), [1, 0, 0]);
    close(Quaternion.IDENTITY.rotate([0.3, -0.4, 0.5]), [0.3, -0.4, 0.5]);
  });

  it('multiplies as the Hamilton product: the right-hand rotation is applied first', () => {
    const yaw = about([0, 0, 1], 90);
    const roll = about([1, 0, 0], 90);
    close(yaw.multiply(roll).rotate([0, 1, 0]), yaw.rotate(roll.rotate([0, 1, 0])));
    close(yaw.multiply(yaw.conjugate()).toArray(), [1, 0, 0, 0]);
  });

  it('normalizes to unit length with a non-negative w', () => {
    close(new Quaternion(-2, 0, 0, 0).normalized().toArray(), [1, 0, 0, 0]);
    close(new Quaternion(0, 3, 0, 4).normalized().toArray(), [0, 0.6, 0, 0.8]);
    expect(new Quaternion(0, 0, 0, 0).normalized().toArray()).toEqual([1, 0, 0, 0]);
  });

  it('gives roll, pitch and yaw in degrees, or radians on request', () => {
    close(about([1, 0, 0], 30).toEuler(), [30, 0, 0]);
    close(about([0, 1, 0], -45).toEuler(), [0, -45, 0]);
    close(about([0, 0, 1], 120).toEuler(), [0, 0, 120]);
    close(about([0, 0, 1], 90).toEuler(false), [0, 0, Math.PI / 2]);
    // Z-Y-X order: yaw 40, then pitch 20, then roll 10.
    const q = about([0, 0, 1], 40).multiply(about([0, 1, 0], 20)).multiply(about([1, 0, 0], 10));
    close(q.toEuler(), [10, 20, 40]);
    // Straight up: pitch stops at 90 degrees.
    expect(about([0, 1, 0], 90).toEuler()[1]).toBeCloseTo(90, 4);
  });
});

describe('wire encoding', () => {
  it('holds x, y, z as int16 over 32767 and derives w', () => {
    const [identity, quarter, general] = decodeOrientation(packed([0, 0, 0], [0, 0, 23170], [16384, -16384, 8192]), 3);
    expect(identity!.toArray()).toEqual([1, 0, 0, 0]);
    close(quarter!.toArray(), [Math.SQRT1_2, 0, 0, Math.SQRT1_2], 4);
    const [x, y, z] = [16384 / 32767, -16384 / 32767, 8192 / 32767];
    close(general!.toArray(), [Math.sqrt(1 - x * x - y * y - z * z), x, y, z], 12);
  });

  it('clamps w to zero when rounding pushes the vector part past unit length', () => {
    const [q] = decodeOrientation(packed([32767, 32767, 0]), 1);
    expect(q!.toArray()).toEqual([0, 1, 1, 0]);
    expect(decodeOrientation(packed([-32768, 0, 0]), 1)[0]!.w).toBe(0);
  });

  it('any length other than six bytes per sample means no orientation for the whole batch', () => {
    expect(decodeOrientation(new Uint8Array(), 3)).toEqual([null, null, null]);
    expect(decodeOrientation(new Uint8Array(12), 3)).toEqual([null, null, null]);
    expect(decodeOrientation(new Uint8Array(24), 3)).toEqual([null, null, null]);
    expect(decodeOrientation(new Uint8Array(6), 0)).toEqual([]);
  });

  it('reads from the right place in a larger buffer', () => {
    const whole = new Uint8Array(10);
    whole.set(packed([0, 0, 32767]), 4);
    expect(decodeOrientation(whole.subarray(4), 1)[0]!.toArray()).toEqual([0, 0, 0, 1]);
  });
});

describe('tare', () => {
  it('passes orientations through until a reference is set', () => {
    const tare = new Tare();
    const q = about([0, 0, 1], 30);
    expect(tare.reference).toBeNull();
    expect(tare.apply(q)).toBe(q);
    expect(tare.apply(null)).toBeNull();
  });

  it('maps the reference pose to the identity and reports the rest relative to it', () => {
    const tare = new Tare();
    const reference = about([0, 0, 1], 50).multiply(about([1, 0, 0], 20));
    expect(tare.zero(reference)).toBe(reference);
    expect(tare.reference).toBe(reference);
    close(tare.apply(reference).toArray(), [1, 0, 0, 0]);
    const turned = reference.multiply(about([0, 1, 0], 15));
    close(tare.apply(turned).toArray(), about([0, 1, 0], 15).toArray());
    expect(tare.apply(null)).toBeNull();
    tare.clear();
    expect(tare.reference).toBeNull();
    expect(tare.apply(turned)).toBe(turned);
  });

  it('zeroes only the heading on request, keeping roll and pitch', () => {
    const tare = new Tare();
    const pose = about([0, 0, 1], 70).multiply(about([0, 1, 0], 25)).multiply(about([1, 0, 0], -10));
    close(tare.zero(pose, true).toEuler(), [0, 0, 70]);
    close(tare.apply(pose).toEuler(), [-10, 25, 0]);
  });

  it('refuses to zero without an orientation', () => {
    expect(() => new Tare().zero(null)).toThrow(RangeError);
    expect(() => new Tare().zero(undefined)).toThrow(/No orientation/);
  });
});
