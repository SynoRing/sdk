// Orientation helpers: quaternion math, wire decoding and SDK-side zeroing.
//
// The ring reports orientation as a unit quaternion that rotates the sensor
// frame into a gravity-aligned reference frame (Z up). There is no
// magnetometer, so the heading (yaw) is relative to an arbitrary start
// direction and drifts slowly.

const DEGREES = 180 / Math.PI;

/** Unit quaternion (w, x, y, z). Immutable. */
export class Quaternion {
  /** No rotation. */
  static readonly IDENTITY: Quaternion = new Quaternion();

  readonly w: number;
  readonly x: number;
  readonly y: number;
  readonly z: number;

  constructor(w = 1, x = 0, y = 0, z = 0) {
    this.w = w;
    this.x = x;
    this.y = y;
    this.z = z;
  }

  /** The components as `[w, x, y, z]`. */
  toArray(): [number, number, number, number] {
    return [this.w, this.x, this.y, this.z];
  }

  /** Serializes as `[w, x, y, z]`. */
  toJSON(): [number, number, number, number] {
    return this.toArray();
  }

  /** The inverse rotation (for a unit quaternion). */
  conjugate(): Quaternion {
    return new Quaternion(this.w, -this.x, -this.y, -this.z);
  }

  /** Hamilton product `this * other`: apply `other` first, then `this`. */
  multiply(other: Quaternion): Quaternion {
    const { w: aw, x: ax, y: ay, z: az } = this;
    const { w: bw, x: bx, y: by, z: bz } = other;
    return new Quaternion(
      aw * bw - ax * bx - ay * by - az * bz,
      aw * bx + ax * bw + ay * bz - az * by,
      aw * by - ax * bz + ay * bw + az * bx,
      aw * bz + ax * by - ay * bx + az * bw,
    );
  }

  /** Unit length with `w >= 0` (`q` and `-q` are the same rotation). */
  normalized(): Quaternion {
    let norm = Math.sqrt(this.w * this.w + this.x * this.x + this.y * this.y + this.z * this.z);
    if (norm === 0) return new Quaternion();
    if (this.w < 0) norm = -norm;
    return new Quaternion(this.w / norm, this.x / norm, this.y / norm, this.z / norm);
  }

  /** Rotate a 3-vector from the sensor frame into the reference frame. */
  rotate(vector: readonly [number, number, number]): [number, number, number] {
    const { w, x, y, z } = this;
    const [vx, vy, vz] = vector;
    // v + 2 * q_vec x (q_vec x v + w * v)
    const cx = y * vz - z * vy + w * vx;
    const cy = z * vx - x * vz + w * vy;
    const cz = x * vy - y * vx + w * vz;
    return [vx + 2 * (y * cz - z * cy), vy + 2 * (z * cx - x * cz), vz + 2 * (x * cy - y * cx)];
  }

  /**
   * `[roll, pitch, yaw]` about X, Y, Z, applied in Z-Y-X order; degrees unless
   * `degrees` is false.
   *
   * Pitch is limited to +/-90 degrees; roll and yaw are ill-defined there.
   */
  toEuler(degrees = true): [number, number, number] {
    const { w, x, y, z } = this;
    const roll = Math.atan2(2 * (w * x + y * z), 1 - 2 * (x * x + y * y));
    const pitch = Math.asin(Math.max(-1, Math.min(1, 2 * (w * y - z * x))));
    const yaw = Math.atan2(2 * (w * z + x * y), 1 - 2 * (y * y + z * z));
    return degrees ? [roll * DEGREES, pitch * DEGREES, yaw * DEGREES] : [roll, pitch, yaw];
  }
}

/**
 * Decode `ImuBatch.orientation` into one quaternion (or null) per sample.
 *
 * The field holds exactly 6 bytes per sample: x, y, z as little-endian int16
 * scaled by 1/32767, with `w = sqrt(max(0, 1 - x*x - y*y - z*z))`. Any other
 * length (including empty, i.e. orientation disabled) yields null for every
 * sample.
 */
export function decodeOrientation(data: Uint8Array, count: number): (Quaternion | null)[] {
  if (count === 0 || data.length !== 6 * count) return new Array<Quaternion | null>(count).fill(null);
  const view = new DataView(data.buffer, data.byteOffset, data.byteLength);
  const result: Quaternion[] = [];
  for (let i = 0; i < count; i += 1) {
    const x = view.getInt16(6 * i, true) / 32767;
    const y = view.getInt16(6 * i + 2, true) / 32767;
    const z = view.getInt16(6 * i + 4, true) / 32767;
    result.push(new Quaternion(Math.sqrt(Math.max(0, 1 - x * x - y * y - z * z)), x, y, z));
  }
  return result;
}

/**
 * SDK-side zero reference; nothing is sent to the ring.
 *
 * After `zero()`, `apply()` reports orientations relative to the stored
 * reference: the reference pose itself maps to the identity. With
 * `headingOnly` only the yaw is zeroed, so the result stays gravity-aligned
 * (roll and pitch keep their meaning).
 */
export class Tare {
  private inverse: Quaternion | null = null;
  private stored: Quaternion | null = null;

  /** The stored reference, or null when none is set. */
  get reference(): Quaternion | null {
    return this.stored;
  }

  /** Store `orientation` as the new reference and return it. */
  zero(orientation: Quaternion | null | undefined, headingOnly = false): Quaternion {
    if (!orientation) throw new RangeError('No orientation to use as the zero reference');
    let reference = orientation;
    if (headingOnly) {
      const half = orientation.toEuler(false)[2] / 2;
      reference = new Quaternion(Math.cos(half), 0, 0, Math.sin(half));
    }
    this.stored = reference;
    this.inverse = reference.conjugate();
    return reference;
  }

  /** Forget the reference; orientations pass through unchanged again. */
  clear(): void {
    this.stored = this.inverse = null;
  }

  /** Orientation relative to the reference (null stays null). */
  apply<T extends Quaternion | null>(orientation: T): T {
    if (orientation === null || this.inverse === null) return orientation;
    return this.inverse.multiply(orientation).normalized() as T;
  }
}
