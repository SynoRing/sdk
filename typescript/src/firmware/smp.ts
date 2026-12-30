// A client for the ring's firmware update service: MCUmgr's Simple Management
// Protocol over one Bluetooth characteristic. A request is an 8-byte header
// and a CBOR map, written in pieces of at most one ATT write each; the
// response comes back the same way in notifications. Requests are strictly
// one at a time.
import { RingError } from '../errors.js';
import type { SmpChannel } from '../transport.js';
import { decodeCbor, encodeCbor, type CborValue } from './cbor.js';
import { hex } from './sha256.js';

const OP_READ = 0;
const OP_WRITE = 2;
const VERSION_2 = 1 << 3;
const GROUP_OS = 0;
const GROUP_IMAGE = 1;
const OS_ECHO = 0;
const OS_RESET = 5;
const OS_PARAMS = 6;
const IMAGE_STATE = 0;
const IMAGE_UPLOAD = 1;
const RC_NOT_SUPPORTED = 8;

/** What every ATT link can carry in one write: the default MTU of 23, minus 3. */
const MIN_WRITE = 20;
/** The longest attribute value there is. */
const MAX_WRITE = 512;
const PROBE_LENGTH = 300;

/** One MCUboot image slot, as the ring reports it. */
export interface ImageSlot {
  /** Image number; 0 on a ring, which has one application image. */
  image: number;
  /** 0 is the slot the ring runs from, 1 the one an update is written to. */
  slot: number;
  version: string;
  /** The image's SHA-256 record, hexadecimal. */
  hash: string;
  /** The ring is running this image. */
  active: boolean;
  /** The image stays after the next reset. An active image that is not confirmed is on trial. */
  confirmed: boolean;
  /** The image is started at the next reset. */
  pending: boolean;
}

/** A request the ring refused, did not answer, or answered unreadably. */
export class SmpError extends RingError {
  /** `timeout`: no answer in time. `refused`: the ring answered with an error code. `protocol`: unreadable answer. */
  readonly kind: 'timeout' | 'refused' | 'protocol';
  /** MCUmgr's error code when the ring refused. */
  readonly rc: number | undefined;

  constructor(kind: SmpError['kind'], message: string, rc?: number) {
    super(message);
    this.kind = kind;
    this.rc = rc;
  }
}

type Reply = { payload: { [key: string]: CborValue }; firstFragment: number; length: number };

export interface SmpClientOptions {
  /** How long to wait for an answer, milliseconds. Default 10 000. */
  timeoutMs?: number;
}

export class SmpClient {
  /** The longest value written in one piece. 20 until `negotiate()` has run. */
  maxWrite = MIN_WRITE;
  /** The largest request the ring takes, header included. 0 until `negotiate()` has run. */
  bufferSize = 0;

  private readonly timeoutMs: number;
  // Answers carry nothing but this number to say which request they belong to, so a client does not start
  // where the one before it on the same link did: a late answer to that one must not pass for an answer here.
  private seq = Math.floor(Math.random() * 256);
  private buffer: Uint8Array = new Uint8Array(0);
  private firstFragment = 0;
  private waiting: { seq: number; resolve: (reply: Reply) => void; reject: (error: Error) => void } | null = null;
  private queue: Promise<unknown> = Promise.resolve();

  constructor(
    private readonly channel: SmpChannel,
    options: SmpClientOptions = {},
  ) {
    this.timeoutMs = options.timeoutMs ?? 10_000;
    channel.onData = (data) => this.receive(data);
  }

  private receive(data: Uint8Array): void {
    if (this.buffer.length === 0) this.firstFragment = data.length;
    const joined = new Uint8Array(this.buffer.length + data.length);
    joined.set(this.buffer);
    joined.set(data, this.buffer.length);
    this.buffer = joined;
    while (this.buffer.length >= 8) {
      // A response is op 1 or 3 with no other bits than the protocol version.
      if ((this.buffer[0]! & 0xe5) !== 0x01) {
        this.buffer = new Uint8Array(0); // Not the start of a response: the rest cannot be trusted either.
        return;
      }
      const total = 8 + ((this.buffer[2]! << 8) | this.buffer[3]!);
      if (this.buffer.length < total) return;
      const frame = this.buffer.subarray(0, total);
      const first = Math.min(this.firstFragment, total);
      this.buffer = this.buffer.slice(total);
      this.firstFragment = this.buffer.length;
      const waiting = this.waiting;
      if (!waiting || frame[6] !== waiting.seq) continue; // An answer nobody waits for any more.
      try {
        const payload = decodeCbor(frame.subarray(8));
        if (typeof payload !== 'object' || payload === null || Array.isArray(payload) || payload instanceof Uint8Array) {
          throw new RangeError('not a map');
        }
        waiting.resolve({ payload, firstFragment: first, length: total });
      } catch (error) {
        waiting.reject(new SmpError('protocol', `The ring's answer could not be read: ${String(error)}`));
      }
    }
  }

  private async exchange(
    op: number,
    group: number,
    id: number,
    payload: { [key: string]: CborValue },
    timeoutMs = this.timeoutMs,
  ): Promise<Reply> {
    const run = this.queue.then(async () => {
      this.seq = (this.seq + 1) & 0xff;
      const seq = this.seq;
      const body = encodeCbor(payload);
      const frame = new Uint8Array(8 + body.length);
      frame.set([op | VERSION_2, 0, body.length >> 8, body.length & 0xff, group >> 8, group & 0xff, seq, id]);
      frame.set(body, 8);
      this.buffer = new Uint8Array(0); // Whatever is left belongs to an answer that came too late.
      let timer: ReturnType<typeof setTimeout> | undefined;
      let giveUp: (error: Error) => void = () => {};
      const answered = new Promise<Reply>((resolve, reject) => {
        this.waiting = { seq, resolve, reject };
        giveUp = reject;
      });
      answered.catch(() => {}); // A failing write below must not leave this one unobserved.
      // The limit is for one step, a write or the answer, not for the whole request: an idle ring listens only
      // every second or so, and a request that goes out in many pieces takes that long more than once.
      const within = (what: string): void => {
        clearTimeout(timer);
        timer = setTimeout(
          () => giveUp(new SmpError('timeout', `${what} within ${Math.round(timeoutMs / 100) / 10} s.`)),
          timeoutMs,
        );
      };
      try {
        for (let at = 0; at < frame.length; at += this.maxWrite) {
          within('The link did not take a request for the ring');
          // Every piece goes out even when the limit has passed: the ring puts pieces together until the
          // length in the header is reached, and half a request would swallow the start of the next one.
          await this.channel.write(frame.subarray(at, at + this.maxWrite));
        }
        within('The ring did not answer');
        const reply = await answered;
        const failure = reply.payload.err;
        const rc =
          typeof failure === 'object' && failure !== null && !Array.isArray(failure) && !(failure instanceof Uint8Array)
            ? failure.rc
            : reply.payload.rc;
        if (typeof rc === 'number' && rc !== 0) {
          throw new SmpError('refused', `The ring refused the request (MCUmgr error ${rc}).`, rc);
        }
        return reply;
      } finally {
        clearTimeout(timer);
        this.waiting = null;
      }
    });
    this.queue = run.catch(() => {});
    return run;
  }

  /** A request that changes nothing on the ring is asked once more when no answer came. */
  private async again(request: () => Promise<Reply>): Promise<Reply> {
    try {
      return await request();
    } catch (error) {
      if (!(error instanceof SmpError) || error.kind !== 'timeout') throw error;
      return request();
    }
  }

  /**
   * Find out how much one write and one request may carry.
   *
   * A platform that knows the ATT MTU says so through the channel. Web
   * Bluetooth does not, so the ring is asked to echo a text longer than any
   * MTU it negotiates: it cuts its answer into notifications of MTU - 3
   * bytes, which is also what one write may carry. On a link whose MTU is
   * larger still the answer arrives whole, and its length is used.
   *
   * A ring that says it does not know one of the two requests is worked with
   * at the smallest sizes. A ring that does not answer is an error: nothing
   * is assumed about it.
   */
  async negotiate(): Promise<void> {
    if (this.channel.maxWriteLength) {
      this.maxWrite = Math.max(MIN_WRITE, Math.min(MAX_WRITE, this.channel.maxWriteLength));
    } else {
      try {
        const reply = await this.again(() => this.exchange(OP_WRITE, GROUP_OS, OS_ECHO, { d: 'x'.repeat(PROBE_LENGTH) }));
        this.maxWrite = Math.max(MIN_WRITE, Math.min(MAX_WRITE, reply.firstFragment));
      } catch (error) {
        if (!(error instanceof SmpError) || error.kind !== 'refused') throw error;
        // The ring has no echo: stay with what always fits.
      }
    }
    try {
      const reply = await this.again(() => this.exchange(OP_READ, GROUP_OS, OS_PARAMS, {}));
      const size = reply.payload.buf_size;
      if (typeof size === 'number' && size > 0) this.bufferSize = size;
    } catch (error) {
      if (!(error instanceof SmpError) || error.kind !== 'refused' || error.rc !== RC_NOT_SUPPORTED) throw error;
    }
    // A ring that does not tell is given requests that fit one write.
    if (!this.bufferSize) this.bufferSize = this.maxWrite;
  }

  /** The image in each slot. */
  async imageSlots(): Promise<ImageSlot[]> {
    return slots((await this.exchange(OP_READ, GROUP_IMAGE, IMAGE_STATE, {})).payload);
  }

  /**
   * Write an image to the ring's spare slot. `sha` identifies the file, so
   * that the ring continues an upload of the same file that was cut off.
   * `onProgress` is called with the number of bytes the ring holds.
   */
  async upload(image: Uint8Array, sha: Uint8Array, onProgress?: (sentBytes: number) => void): Promise<void> {
    if (!this.bufferSize) await this.negotiate();
    const room = (first: boolean): number => this.bufferSize - (first ? 96 : 32);
    if (room(true) < 16) {
      throw new SmpError('protocol', `The ring takes requests of ${this.bufferSize} bytes, too small for an upload.`);
    }
    let offset = 0;
    let stalled = 0;
    while (offset < image.length) {
      const first = offset === 0;
      const data = image.subarray(offset, offset + room(first));
      const request: { [key: string]: CborValue } = first
        ? { image: 0, len: image.length, off: 0, sha, data }
        : { off: offset, data };
      let reply: Reply | undefined;
      for (let attempt = 1; !reply; attempt += 1) {
        try {
          // The first request makes the ring erase the slot, which takes a while.
          reply = await this.exchange(OP_WRITE, GROUP_IMAGE, IMAGE_UPLOAD, request, first ? 60_000 : this.timeoutMs);
        } catch (error) {
          // The ring answers a repeated piece with the offset it wants next, so repeating is safe.
          if (!(error instanceof SmpError) || error.kind !== 'timeout' || attempt >= 3) throw error;
        }
      }
      const next = reply.payload.off;
      if (typeof next !== 'number' || next < 0 || next > image.length) {
        throw new SmpError('protocol', 'The ring answered an upload request without a usable offset.');
      }
      stalled = next > offset ? 0 : stalled + 1;
      if (stalled >= 3) throw new SmpError('protocol', `The upload does not advance past byte ${offset}.`);
      offset = next;
      onProgress?.(offset);
    }
  }

  /** Have the image with this hash started at the next reset, on trial. */
  async markForTest(hash: Uint8Array): Promise<ImageSlot[]> {
    return slots((await this.exchange(OP_WRITE, GROUP_IMAGE, IMAGE_STATE, { hash, confirm: false })).payload);
  }

  /** Reset the ring. It may restart before its answer is out, so a missing answer is not an error. */
  async reset(): Promise<void> {
    try {
      await this.exchange(OP_WRITE, GROUP_OS, OS_RESET, {}, 3000);
    } catch (error) {
      if (error instanceof SmpError && error.kind === 'refused') throw error;
    }
  }
}

function slots(payload: { [key: string]: CborValue }): ImageSlot[] {
  const images = payload.images;
  if (!Array.isArray(images)) throw new SmpError('protocol', 'The ring did not list its image slots.');
  return images.map((entry) => {
    const item = (typeof entry === 'object' && entry !== null ? entry : {}) as { [key: string]: CborValue };
    return {
      image: typeof item.image === 'number' ? item.image : 0,
      slot: typeof item.slot === 'number' ? item.slot : 0,
      version: typeof item.version === 'string' ? item.version : '',
      hash: item.hash instanceof Uint8Array ? hex(item.hash) : '',
      active: item.active === true,
      confirmed: item.confirmed === true,
      pending: item.pending === true,
    };
  });
}
