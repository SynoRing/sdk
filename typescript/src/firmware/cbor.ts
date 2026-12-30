// The part of CBOR (RFC 8949) that MCUmgr's management protocol uses:
// integers, byte and text strings, arrays, maps with text keys, booleans and
// null. The decoder also accepts indefinite-length arrays and maps, which is
// how the ring's encoder writes them, and floats.

export type CborValue =
  | number
  | string
  | boolean
  | null
  | undefined
  | Uint8Array
  | CborValue[]
  | { [key: string]: CborValue };

const encoder = new TextEncoder();
const decoder = new TextDecoder();

function head(major: number, value: number, out: number[]): void {
  const m = major << 5;
  if (value < 24) out.push(m | value);
  else if (value < 0x100) out.push(m | 24, value);
  else if (value < 0x1_0000) out.push(m | 25, value >> 8, value & 0xff);
  else if (value < 0x1_0000_0000) out.push(m | 26, value >>> 24, (value >> 16) & 0xff, (value >> 8) & 0xff, value & 0xff);
  else {
    const high = Math.floor(value / 0x1_0000_0000);
    const low = value >>> 0;
    out.push(m | 27, high >>> 24, (high >> 16) & 0xff, (high >> 8) & 0xff, high & 0xff);
    out.push(low >>> 24, (low >> 16) & 0xff, (low >> 8) & 0xff, low & 0xff);
  }
}

function write(value: CborValue, out: number[]): void {
  if (typeof value === 'number') {
    if (!Number.isSafeInteger(value)) throw new RangeError(`CBOR: ${value} is not an integer this encoder writes.`);
    if (value >= 0) head(0, value, out);
    else head(1, -1 - value, out);
  } else if (typeof value === 'string') {
    const bytes = encoder.encode(value);
    head(3, bytes.length, out);
    for (const byte of bytes) out.push(byte);
  } else if (typeof value === 'boolean') {
    out.push(value ? 0xf5 : 0xf4);
  } else if (value === null) {
    out.push(0xf6);
  } else if (value === undefined) {
    out.push(0xf7);
  } else if (value instanceof Uint8Array) {
    head(2, value.length, out);
    for (const byte of value) out.push(byte);
  } else if (Array.isArray(value)) {
    head(4, value.length, out);
    for (const item of value) write(item, out);
  } else {
    const entries = Object.entries(value);
    head(5, entries.length, out);
    for (const [key, item] of entries) {
      write(key, out);
      write(item, out);
    }
  }
}

/** Encode a value. Maps keep the order of their keys. */
export function encodeCbor(value: CborValue): Uint8Array {
  const out: number[] = [];
  write(value, out);
  return Uint8Array.from(out);
}

const BREAK = Symbol('break');

class Reader {
  private offset = 0;
  private readonly view: DataView;

  constructor(private readonly data: Uint8Array) {
    this.view = new DataView(data.buffer, data.byteOffset, data.byteLength);
  }

  get done(): boolean {
    return this.offset >= this.data.length;
  }

  private take(count: number): number {
    if (this.offset + count > this.data.length) throw new RangeError('CBOR: the data ends inside a value.');
    const at = this.offset;
    this.offset += count;
    return at;
  }

  private argument(info: number): number {
    if (info < 24) return info;
    if (info === 24) return this.view.getUint8(this.take(1));
    if (info === 25) return this.view.getUint16(this.take(2));
    if (info === 26) return this.view.getUint32(this.take(4));
    if (info === 27) {
      const at = this.take(8);
      const value = this.view.getUint32(at) * 0x1_0000_0000 + this.view.getUint32(at + 4);
      if (!Number.isSafeInteger(value)) throw new RangeError('CBOR: an integer is too large.');
      return value;
    }
    throw new RangeError(`CBOR: additional information ${info} is not valid here.`);
  }

  private chunk(major: number, info: number): Uint8Array {
    if (info !== 31) {
      const length = this.argument(info);
      const at = this.take(length);
      return this.data.subarray(at, at + length);
    }
    // Indefinite length: definite-length chunks of the same type up to a break.
    const parts: Uint8Array[] = [];
    for (;;) {
      const initial = this.view.getUint8(this.take(1));
      if (initial === 0xff) break;
      if (initial >> 5 !== major || (initial & 31) === 31) throw new RangeError('CBOR: malformed string chunk.');
      parts.push(this.chunk(major, initial & 31));
    }
    const joined = new Uint8Array(parts.reduce((sum, part) => sum + part.length, 0));
    let at = 0;
    for (const part of parts) {
      joined.set(part, at);
      at += part.length;
    }
    return joined;
  }

  read(allowBreak = false): CborValue | typeof BREAK {
    const initial = this.view.getUint8(this.take(1));
    const major = initial >> 5;
    const info = initial & 31;
    switch (major) {
      case 0:
        return this.argument(info);
      case 1:
        return -1 - this.argument(info);
      case 2:
        return this.chunk(2, info).slice();
      case 3:
        return decoder.decode(this.chunk(3, info));
      case 4: {
        const items: CborValue[] = [];
        if (info === 31) {
          for (;;) {
            const item = this.read(true);
            if (item === BREAK) break;
            items.push(item);
          }
        } else {
          for (let left = this.argument(info); left > 0; left -= 1) items.push(this.value());
        }
        return items;
      }
      case 5: {
        const map: { [key: string]: CborValue } = {};
        const entry = (key: CborValue): void => {
          if (typeof key !== 'string') throw new RangeError('CBOR: only text keys are supported in maps.');
          map[key] = this.value();
        };
        if (info === 31) {
          for (;;) {
            const key = this.read(true);
            if (key === BREAK) break;
            entry(key);
          }
        } else {
          for (let left = this.argument(info); left > 0; left -= 1) entry(this.value());
        }
        return map;
      }
      case 6:
        this.argument(info); // A tag: its content is the value.
        return this.value();
      default:
        if (info === 20) return false;
        if (info === 21) return true;
        if (info === 22) return null;
        if (info === 23) return undefined;
        if (info === 25) return float16(this.view.getUint16(this.take(2)));
        if (info === 26) return this.view.getFloat32(this.take(4));
        if (info === 27) return this.view.getFloat64(this.take(8));
        if (info === 31 && allowBreak) return BREAK;
        throw new RangeError(`CBOR: simple value ${info} is not supported.`);
    }
  }

  value(): CborValue {
    return this.read() as CborValue;
  }
}

function float16(bits: number): number {
  const sign = bits & 0x8000 ? -1 : 1;
  const exponent = (bits >> 10) & 0x1f;
  const mantissa = bits & 0x3ff;
  if (exponent === 0) return sign * mantissa * 2 ** -24;
  if (exponent === 31) return mantissa ? NaN : sign * Infinity;
  return sign * (mantissa + 1024) * 2 ** (exponent - 25);
}

/** Decode one value. Throws a RangeError when the data is not one whole value. */
export function decodeCbor(data: Uint8Array): CborValue {
  const reader = new Reader(data);
  const value = reader.value();
  if (!reader.done) throw new RangeError('CBOR: there is data after the value.');
  return value;
}
