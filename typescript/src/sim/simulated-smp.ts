// The simulated ring's firmware update service: enough of MCUmgr and MCUboot
// for an update to run from the first request to the confirmed new image,
// with the real framing (requests in several writes, answers cut at the ATT
// MTU, indefinite-length maps as the ring's encoder writes them).
import { RingDisconnected } from '../errors.js';
import { decodeCbor, encodeCbor, type CborValue } from '../firmware/cbor.js';
import { readFirmwareImage } from '../firmware/image.js';
import { hex, sha256 } from '../firmware/sha256.js';
import type { SmpChannel } from '../transport.js';

export interface SimulatedSlot {
  version: string;
  /** SHA-256 record of the image, hexadecimal. */
  hash: string;
  confirmed: boolean;
  pending: boolean;
}

type Fields = { [key: string]: CborValue };

const RC_UNKNOWN = 1;
const RC_INVALID = 3;
const RC_NOT_SUPPORTED = 8;

export class SimulatedSmp {
  /** ATT MTU of the simulated link: one write or notification carries 3 bytes less. */
  attMtu: number;
  /** The largest request the service takes, header included. */
  bufferSize: number;
  /** Test control: the next this many answers are lost on the way. */
  dropAnswers = 0;
  /** Test control: the next new image does not start, so the bootloader keeps the previous one. */
  newImageFails = false;
  /** Test control: the next new image starts but never confirms itself. */
  newImageStaysUnconfirmed = false;
  /** Test control: the service does not know the echo command. */
  echo = true;
  /** Slot 0, the running image, then slot 1 when it holds one. */
  slots: SimulatedSlot[];
  /** Every request received, as "group/command", oldest first. */
  readonly requests: string[] = [];
  /** Length of every write received, oldest first. */
  readonly writes: number[] = [];

  // Like the characteristic it stands for: every open channel sees every answer, and pieces written through
  // different channels land in the same request.
  private readonly channels = new Set<SmpChannel>();
  private link = 0;
  private incoming: Uint8Array = new Uint8Array(0);
  private upload: { sha: string; data: Uint8Array; received: number } | null = null;

  constructor(
    private readonly ring: { isConnected(): boolean; restart(): void; delayMs: number },
    options: { attMtu?: number; bufferSize?: number; version: string },
  ) {
    this.attMtu = options.attMtu ?? 247;
    this.bufferSize = options.bufferSize ?? 2475;
    this.slots = [
      { version: options.version, hash: hex(sha256(new TextEncoder().encode(options.version))), confirmed: true, pending: false },
    ];
  }

  open(): SmpChannel {
    const channel: SmpChannel = {
      onData: null,
      write: async (data) => {
        if (!this.ring.isConnected()) throw new RingDisconnected('Ring is disconnected.');
        if (data.length > this.attMtu - 3) {
          throw new Error(`A write of ${data.length} bytes does not fit the ATT MTU of ${this.attMtu}.`);
        }
        this.writes.push(data.length);
        this.receive(data.slice());
      },
      close: async () => {
        this.channels.delete(channel);
      },
    };
    this.channels.add(channel);
    return channel;
  }

  /** The link went down: a request in pieces is forgotten. */
  linkDown(): void {
    this.channels.clear();
    this.link += 1;
    this.incoming = new Uint8Array(0);
  }

  /**
   * The bootloader's part of a restart: start a pending image on trial, or
   * go back to the previous image when the trial one was never confirmed.
   * Returns the version that runs afterwards.
   */
  bootImage(): string {
    const [running, spare] = this.slots as [SimulatedSlot, SimulatedSlot | undefined];
    if (spare?.pending) {
      spare.pending = false;
      if (this.newImageFails) {
        this.newImageFails = false;
      } else {
        this.slots = [{ ...spare, confirmed: !this.newImageStaysUnconfirmed }, { ...running }];
        this.newImageStaysUnconfirmed = false;
      }
    } else if (!running.confirmed && spare) {
      this.slots = [{ ...spare, confirmed: true }, { ...running }];
    }
    this.upload = null;
    return this.slots[0]!.version;
  }

  private receive(data: Uint8Array): void {
    const joined = new Uint8Array(this.incoming.length + data.length);
    joined.set(this.incoming);
    joined.set(data, this.incoming.length);
    this.incoming = joined;
    while (this.incoming.length >= 8) {
      const total = 8 + ((this.incoming[2]! << 8) | this.incoming[3]!);
      if (this.incoming.length < total) return;
      const frame = this.incoming.subarray(0, total);
      this.incoming = this.incoming.slice(total);
      this.answer(frame);
    }
  }

  private answer(frame: Uint8Array): void {
    const op = frame[0]! & 7;
    const group = (frame[4]! << 8) | frame[5]!;
    const id = frame[7]!;
    this.requests.push(`${group}/${id}`);
    let reply: Fields;
    let restart = false;
    try {
      const request = frame.length > this.bufferSize ? null : (decodeCbor(frame.subarray(8)) as Fields);
      if (!request) reply = { rc: 2 };
      else if (group === 0 && id === 0 && this.echo) reply = { r: request.d };
      else if (group === 0 && id === 5) {
        reply = {};
        restart = true;
      } else if (group === 0 && id === 6) reply = { buf_size: this.bufferSize, buf_count: 4 };
      else if (group === 1 && id === 0) reply = op === 2 ? this.setState(request) : this.state();
      else if (group === 1 && id === 1) reply = this.takeUpload(request);
      else reply = { rc: RC_NOT_SUPPORTED };
    } catch {
      reply = { rc: RC_UNKNOWN };
    }
    const body = encodeCbor(reply);
    // The ring's encoder writes the outer map with indefinite length.
    const indefinite = new Uint8Array(body.length + 1);
    indefinite.set(body);
    indefinite[0] = 0xbf;
    indefinite[body.length] = 0xff;
    const out = new Uint8Array(8 + indefinite.length);
    out.set([(frame[0]! & 0x18) | (op + 1), 0, indefinite.length >> 8, indefinite.length & 0xff, frame[4]!, frame[5]!, frame[6]!, id]);
    out.set(indefinite, 8);
    const link = this.link;
    if (this.dropAnswers > 0) this.dropAnswers -= 1;
    else {
      setTimeout(() => {
        if (this.link !== link) return;
        for (let at = 0; at < out.length; at += this.attMtu - 3) {
          for (const channel of [...this.channels]) channel.onData?.(out.slice(at, at + this.attMtu - 3));
        }
      }, this.ring.delayMs);
    }
    if (restart) setTimeout(() => this.ring.restart(), this.ring.delayMs + 5);
  }

  private state(): Fields {
    return {
      images: this.slots.map((slot, i) => ({
        image: 0,
        slot: i,
        version: slot.version,
        hash: Uint8Array.from(slot.hash.match(/../g)!, (byte) => parseInt(byte, 16)),
        bootable: true,
        pending: slot.pending,
        confirmed: slot.confirmed,
        active: i === 0,
        permanent: false,
      })),
      splitStatus: 0,
    };
  }

  private setState(request: Fields): Fields {
    const hash = request.hash instanceof Uint8Array ? hex(request.hash) : '';
    const spare = this.slots[1];
    if (!spare || spare.hash !== hash) return { rc: RC_INVALID };
    spare.pending = true;
    return this.state();
  }

  private takeUpload(request: Fields): Fields {
    const { off, data } = request;
    if (typeof off !== 'number' || !(data instanceof Uint8Array)) return { rc: RC_INVALID };
    if (off === 0) {
      const sha = request.sha instanceof Uint8Array ? hex(request.sha) : '';
      const total = request.len;
      if (typeof total !== 'number' || total <= 0) return { rc: RC_INVALID };
      // The same file again: carry on where the last upload stopped.
      if (this.upload && sha && this.upload.sha === sha && this.upload.received > 0 && this.upload.received < total) {
        return { off: this.upload.received };
      }
      this.upload = { sha, data: new Uint8Array(total), received: 0 };
      this.slots.length = 1; // The slot is erased.
    }
    const upload = this.upload;
    if (!upload) return { rc: RC_INVALID };
    if (off !== upload.received) return { off: upload.received };
    if (off + data.length > upload.data.length) return { rc: RC_INVALID };
    upload.data.set(data, off);
    upload.received += data.length;
    if (upload.received === upload.data.length) {
      try {
        const image = readFirmwareImage(upload.data);
        this.slots[1] = { version: image.version, hash: image.hash, confirmed: false, pending: false };
      } catch {
        this.upload = null;
        return { rc: RC_INVALID };
      }
    }
    return { off: upload.received };
  }
}
