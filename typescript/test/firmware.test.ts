// Firmware update: hashing, CBOR, the image format, the release manifest, the
// management protocol and a whole update, all against the simulated ring.
import { createHash } from 'node:crypto';

import { describe, expect, it } from 'vitest';

import { decodeCbor, encodeCbor } from '../src/firmware/cbor.js';
import {
  LATEST_MANIFEST_URL,
  SmpClient,
  checkFirmwareDownload,
  compareFirmwareVersions,
  firmwareOffer,
  hex,
  parseFirmwareManifest,
  readFirmwareImage,
  readImageSlots,
  sha256,
  updateFirmware,
  type FirmwareUpdateProgress,
} from '../src/firmware/index.js';
import {
  FirmwareUpdateError,
  MAX_PROTO_VERSION,
  MIN_PROTO_VERSION,
  RingBusy,
  RingError,
  RingSession,
  SMP_UUIDS,
  Unsupported,
  type Transport,
} from '../src/index.js';
import { SmpError } from '../src/firmware/smp.js';
import { SimulatedRing, type SimulatedRingOptions } from '../src/sim/simulated-ring.js';
import { WebBluetoothTransport, requestRing, type BluetoothLike } from '../src/web-bluetooth/index.js';
import { bytes } from './helpers.js';

const nodeSha = (data: Uint8Array): string => createHash('sha256').update(data).digest('hex');

/** A signed-looking MCUboot image: header, payload and the SHA-256 record. */
function makeImage(version: [number, number, number], size = 6000, seed = 1): Uint8Array {
  const headerSize = 32;
  const body = new Uint8Array(headerSize + size);
  const view = new DataView(body.buffer);
  view.setUint32(0, 0x96f3b83d, true);
  view.setUint16(8, headerSize, true);
  view.setUint32(12, size, true);
  view.setUint8(20, version[0]);
  view.setUint8(21, version[1]);
  view.setUint16(22, version[2], true);
  view.setUint32(24, 42, true);
  for (let i = 0, x = seed; i < size; i += 1) {
    x = (x * 1103515245 + 12345) >>> 0;
    body[headerSize + i] = x >>> 24;
  }
  const digest = createHash('sha256').update(body).digest();
  const image = new Uint8Array(body.length + 4 + 4 + 32 + 4 + 6);
  image.set(body);
  const tlv = new DataView(image.buffer, body.length);
  tlv.setUint16(0, 0x6907, true);
  tlv.setUint16(2, 4 + 4 + 32 + 4 + 6, true);
  tlv.setUint16(4, 0x10, true);
  tlv.setUint16(6, 32, true);
  image.set(digest, body.length + 8);
  tlv.setUint16(40, 0x22, true); // a stand-in for the signature record
  tlv.setUint16(42, 6, true);
  return image;
}

const FAST = { reconnect: { initialBackoffMs: 5, maxBackoffMs: 20, maxAttempts: null }, clockSync: false } as const;

async function opened(options: SimulatedRingOptions = {}): Promise<{ ring: SimulatedRing; session: RingSession }> {
  const ring = new SimulatedRing({ fwVersion: '1.0.0', ...options });
  const session = new RingSession(ring, FAST);
  await session.open();
  return { ring, session };
}

describe('sha256', () => {
  it('matches the platform for every padding case', () => {
    expect(hex(sha256(new Uint8Array(0)))).toBe('e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855');
    expect(hex(sha256(new TextEncoder().encode('abc')))).toBe(
      'ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad',
    );
    for (const length of [1, 55, 56, 57, 63, 64, 65, 119, 120, 1000, 70_001]) {
      const data = Uint8Array.from({ length }, (_, i) => (i * 31 + length) & 0xff);
      expect(hex(sha256(data)), `length ${length}`).toBe(nodeSha(data));
    }
  });

  it('hashes a view into a larger buffer', () => {
    const whole = Uint8Array.from({ length: 300 }, (_, i) => i & 0xff);
    expect(hex(sha256(whole.subarray(17, 211)))).toBe(nodeSha(whole.slice(17, 211)));
  });
});

describe('cbor', () => {
  it('writes the encodings MCUmgr expects', () => {
    expect(hex(encodeCbor({}))).toBe('a0');
    expect(hex(encodeCbor({ off: 0 }))).toBe('a1636f666600');
    expect(hex(encodeCbor({ len: 270978 }))).toBe('a1636c656e1a00042282');
    expect(hex(encodeCbor({ data: bytes('0102'), confirm: false }))).toBe('a26464617461420102' + '67636f6e6669726df4');
    expect(hex(encodeCbor([23, 24, 255, 256, 65535, 65536, -1, -25]))).toBe('88171818' + '18ff' + '190100' + '19ffff' + '1a00010000' + '20' + '3818');
  });

  it('reads back what it writes', () => {
    const value = { images: [{ slot: 0, version: '0.2.0', hash: bytes('00ff10'), active: true, n: null }], rc: -3, big: 2 ** 40 };
    expect(decodeCbor(encodeCbor(value))).toEqual(value);
  });

  it('reads indefinite-length maps, arrays and strings, as the ring writes them', () => {
    // {"images": [_ {"slot": 1, "hash": h'aabb'}], "splitStatus": 0}, all indefinite.
    const data = bytes('bf' + '66696d61676573' + '9f' + 'bf' + '64736c6f7401' + '6468617368' + '42aabb' + 'ff' + 'ff' + '6b73706c6974537461747573' + '00' + 'ff');
    expect(decodeCbor(data)).toEqual({ images: [{ slot: 1, hash: bytes('aabb') }], splitStatus: 0 });
    expect(decodeCbor(bytes('7f' + '6161' + '626263' + 'ff'))).toBe('abc');
  });

  it('refuses data that is not one whole value', () => {
    expect(() => decodeCbor(bytes('a1636f6666'))).toThrow(RangeError);
    expect(() => decodeCbor(bytes('0000'))).toThrow(RangeError);
    expect(() => decodeCbor(bytes('a10102'))).toThrow(RangeError);
    expect(() => encodeCbor(1.5)).toThrow(RangeError);
  });
});

describe('readFirmwareImage', () => {
  it('reads version, build and hash', () => {
    const image = makeImage([1, 4, 258]);
    const info = readFirmwareImage(image);
    expect(info).toEqual({ version: '1.4.258', build: 42, hash: nodeSha(image.subarray(0, 32 + 6000)), size: image.length });
    // The same from a view that does not start at its buffer's beginning.
    const shifted = new Uint8Array(image.length + 9);
    shifted.set(image, 9);
    expect(readFirmwareImage(shifted.subarray(9)).hash).toBe(info.hash);
  });

  it('refuses what is not a sound image', () => {
    const image = makeImage([1, 0, 0]);
    const stage = (data: Uint8Array): unknown => {
      try {
        readFirmwareImage(data);
      } catch (error) {
        return error instanceof FirmwareUpdateError ? `${error.stage}: ${error.message}` : error;
      }
      return 'accepted';
    };
    expect(stage(new TextEncoder().encode('{"not": "an image", "but": "long enough"}'))).toMatch(/^prepare: .*not a signed MCUboot image/);
    expect(stage(image.subarray(0, 20))).toMatch(/too short/);
    expect(stage(image.subarray(0, 3000))).toMatch(/cut short/);
    expect(stage(image.subarray(0, 32 + 6000))).toMatch(/no SHA-256 record/);
    const damaged = image.slice();
    damaged[500]! ^= 1;
    expect(stage(damaged)).toMatch(/damaged/);
  });
});

const MANIFEST = {
  schema: 1,
  version: '0.2.0',
  tag: 'v0.2.0',
  prerelease: false,
  date: '2026-12-30T09:03:43Z',
  commit: '7efaa6e',
  protocol: { version: '0.1.1', wire: 101 },
  notes: 'https://github.com/SynoRing/ring-firmware/releases/tag/v0.2.0',
  future_field: { ignored: true },
  images: [
    {
      board: 'ringv4',
      model: 'SynoRing',
      hw_revisions: ['v4'],
      ota: {
        file: 'synoring-ringv4-0.2.0.bin',
        url: 'https://github.com/SynoRing/ring-firmware/releases/download/v0.2.0/synoring-ringv4-0.2.0.bin',
        size: 270972,
        sha256: 'AB'.repeat(32),
        image_hash: 'cd'.repeat(32),
      },
      full: { file: 'x.hex', url: 'https://example.invalid/x.hex', size: 1, sha256: '00'.repeat(32) },
    },
  ],
};

describe('release manifest', () => {
  it('points at the latest release of the firmware repository', () => {
    expect(LATEST_MANIFEST_URL).toBe('https://github.com/SynoRing/ring-firmware/releases/latest/download/manifest.json');
  });

  it('parses text and values, and ignores what it does not know', () => {
    const manifest = parseFirmwareManifest(JSON.stringify(MANIFEST));
    expect(parseFirmwareManifest(MANIFEST)).toEqual(manifest);
    expect(manifest.version).toBe('0.2.0');
    expect(manifest.protocol).toEqual({ version: '0.1.1', wire: 101 });
    expect(manifest.images).toEqual([
      {
        board: 'ringv4',
        model: 'SynoRing',
        hwRevisions: ['v4'],
        ota: { file: MANIFEST.images[0]!.ota.file, url: MANIFEST.images[0]!.ota.url, size: 270972, sha256: 'ab'.repeat(32), imageHash: 'cd'.repeat(32) },
      },
    ]);
  });

  it('refuses a newer layout and broken manifests', () => {
    expect(() => parseFirmwareManifest({ ...MANIFEST, schema: 2 })).toThrow(/layout 2 is not supported.*Update the application/);
    expect(() => parseFirmwareManifest('<html>')).toThrow(/not JSON/);
    expect(() => parseFirmwareManifest([])).toThrow(RingError);
    expect(() => parseFirmwareManifest({ ...MANIFEST, version: undefined })).toThrow(/"version" is missing/);
    expect(() => parseFirmwareManifest({ ...MANIFEST, protocol: { version: '0.1.1' } })).toThrow(/protocol.wire/);
    const short = structuredClone(MANIFEST);
    short.images[0]!.ota.sha256 = 'abcd';
    expect(() => parseFirmwareManifest(short)).toThrow(/ota.sha256" is not a SHA-256/);
  });

  it('orders versions like semantic versioning', () => {
    const ordered = ['junk', '0.1.9', '0.2.0-dev', '0.2.0-rc.2', '0.2.0-rc.10', '0.2.0-rc1', '0.2.0-rc2', '0.2.0', '0.2.1-dev', '0.10.0', '1.0.0'];
    for (let i = 0; i < ordered.length; i += 1) {
      for (let j = 0; j < ordered.length; j += 1) {
        expect(Math.sign(compareFirmwareVersions(ordered[i]!, ordered[j]!)), `${ordered[i]} vs ${ordered[j]}`).toBe(Math.sign(i - j));
      }
    }
    expect(compareFirmwareVersions('v0.2.0', '0.2.0+build5')).toBe(0);
  });

  it('says what a release means for a ring', () => {
    const manifest = parseFirmwareManifest(MANIFEST);
    const supported = [MIN_PROTO_VERSION, MAX_PROTO_VERSION] as const;
    const ring = { model: 'SynoRing', hwRevision: 'v4', fwVersion: '0.2.0-dev' };
    expect(firmwareOffer(manifest, ring, supported)).toEqual({ state: 'available', image: manifest.images[0], version: '0.2.0' });
    expect(firmwareOffer(manifest, { ...ring, fwVersion: '0.2.0' }, supported)).toEqual({ state: 'current' });
    expect(firmwareOffer(manifest, { ...ring, fwVersion: '0.2.1-dev' }, supported)).toEqual({ state: 'current' });
    expect(firmwareOffer(manifest, { ...ring, hwRevision: 'v5' }, supported)).toEqual({ state: 'unsupported-ring' });
    expect(firmwareOffer(manifest, { ...ring, model: 'Other' }, supported)).toEqual({ state: 'unsupported-ring' });
    expect(firmwareOffer({ ...manifest, protocol: { version: '0.2.0', wire: 200 } }, ring, supported)).toEqual({
      state: 'unsupported-protocol',
      version: '0.2.0',
      protocol: '0.2.0',
    });
  });

  it('checks a download against its entry', () => {
    const data = makeImage([0, 2, 0]);
    const entry = { file: 'fw.bin', url: 'https://example.invalid/fw.bin', size: data.length, sha256: nodeSha(data).toUpperCase() };
    expect(() => checkFirmwareDownload(data, entry)).not.toThrow();
    expect(() => checkFirmwareDownload(data.subarray(1), entry)).toThrow(/is 6081 bytes; the release says 6082/);
    const other = data.slice();
    other[40]! ^= 1;
    expect(() => checkFirmwareDownload(other, entry)).toThrow(/does not match the SHA-256/);
  });
});

describe('SmpClient', () => {
  it('measures what one write may carry from the way the ring cuts its answer', async () => {
    // At an MTU larger than the probe's answer, the answer arrives whole and its length is all that is known.
    for (const [attMtu, expected] of [[23, 20], [185, 182], [247, 244], [517, 315]] as const) {
      const { ring, session } = await opened({ attMtu });
      const client = new SmpClient(await ring.smp());
      expect(client.maxWrite).toBe(20);
      await client.negotiate();
      expect(client.maxWrite, `MTU ${attMtu}`).toBe(expected);
      expect(client.bufferSize).toBe(2475);
      expect(Math.max(...ring.firmware.writes)).toBeLessThanOrEqual(20); // the probe itself always fits
      await session.close();
    }
  });

  it('keeps to 20 bytes when the ring cannot echo, and uses what the platform says when it knows', async () => {
    const { ring, session } = await opened({ attMtu: 100 });
    ring.firmware.echo = false;
    const client = new SmpClient(await ring.smp());
    await client.negotiate();
    expect(client.maxWrite).toBe(20);

    const known = new SmpClient(Object.defineProperty(await ring.smp(), 'maxWriteLength', { value: 97 }));
    await known.negotiate();
    expect(known.maxWrite).toBe(97);
    expect(ring.firmware.requests.filter((r) => r === '0/0')).toHaveLength(1); // no second probe
    await session.close();
  });

  it('gives every write and the answer their own time on a slow link', async () => {
    const { ring, session } = await opened();
    const channel = await ring.smp();
    const write = channel.write.bind(channel);
    let slowest = 0;
    channel.write = async (data) => {
      const started = performance.now();
      await new Promise((resolve) => setTimeout(resolve, 25));
      await write(data);
      slowest = Math.max(slowest, performance.now() - started);
    };
    // The probe goes out in 16 pieces: 400 ms and more, against a limit of 250 ms.
    const client = new SmpClient(channel, { timeoutMs: 250 });
    const started = performance.now();
    await client.negotiate();
    expect(performance.now() - started).toBeGreaterThan(300);
    expect(slowest).toBeLessThan(250);
    expect(client.maxWrite).toBe(244);
    expect(client.bufferSize).toBe(2475);
    await session.close();
  });

  it('asks once more when an answer is lost, and does not take a silent ring for a small one', async () => {
    const { ring, session } = await opened();
    ring.firmware.dropAnswers = 1;
    const client = new SmpClient(await ring.smp(), { timeoutMs: 60 });
    await client.negotiate();
    expect([client.maxWrite, client.bufferSize]).toEqual([244, 2475]);

    ring.firmware.dropAnswers = 100;
    const unheard = new SmpClient(await ring.smp(), { timeoutMs: 60 });
    const image = makeImage([1, 1, 0]);
    const failure = await unheard.upload(image, sha256(image)).then(
      () => null,
      (error: unknown) => error,
    );
    expect(failure).toBeInstanceOf(SmpError);
    expect((failure as SmpError).kind).toBe('timeout');
    expect(String(failure)).toMatch(/did not answer/);
    expect(unheard.bufferSize).toBe(0);
    expect(ring.firmware.requests.filter((r) => r === '1/1')).toHaveLength(0); // nothing was uploaded
    await session.close();
  });

  it('lists the slots', async () => {
    const { ring, session } = await opened();
    expect(await readImageSlots(session)).toEqual([
      { image: 0, slot: 0, version: '1.0.0', hash: ring.firmware.slots[0]!.hash, active: true, confirmed: true, pending: false },
    ]);
    await session.close();
  });
});

describe('updateFirmware', () => {
  it('uploads, restarts the ring and waits for the confirmed image', async () => {
    const { ring, session } = await opened({ attMtu: 185, rebootMs: 30 });
    const image = makeImage([1, 1, 0], 9000);
    const { hash } = readFirmwareImage(image);
    const progress: FirmwareUpdateProgress[] = [];
    const events: string[] = [];
    session.on('connection', (event) => events.push(event.type));

    const result = await updateFirmware(session, image, { onProgress: (p) => progress.push(p), expectedHash: hash.toUpperCase() });

    expect(result.alreadyCurrent).toBe(false);
    expect(result.image.version).toBe('1.1.0');
    expect(result.slots[0]).toMatchObject({ slot: 0, version: '1.1.0', hash, active: true, confirmed: true });
    expect(result.slots[1]).toMatchObject({ slot: 1, version: '1.0.0', active: false });
    expect(session.info?.fwVersion).toBe('1.1.0');
    expect(session.isConnected).toBe(true);
    expect(events).toContain('disconnected');
    expect(events.at(-1)).toBe('connected');

    expect([...new Set(progress.map((p) => p.stage))]).toEqual(['prepare', 'upload', 'verify', 'activate', 'reboot', 'confirm']);
    const uploads = progress.filter((p) => p.stage === 'upload').map((p) => p.sentBytes);
    expect(uploads[0]).toBe(0);
    expect(uploads.at(-1)).toBe(image.length);
    expect([...uploads].sort((a, b) => a - b)).toEqual(uploads);
    expect(progress.every((p) => p.totalBytes === image.length)).toBe(true);
    expect(Math.max(...ring.firmware.writes)).toBe(182); // never more than the MTU allows
    expect(ring.firmware.requests.filter((r) => r === '1/1').length).toBe(Math.ceil(image.length / 2475) + 1 - 1);

    // The same image again: nothing is sent.
    const before = ring.firmware.requests.length;
    const again = await updateFirmware(session, image);
    expect(again.alreadyCurrent).toBe(true);
    expect(ring.firmware.requests.length).toBe(before + 1);
    await session.close();
  });

  it('works over the smallest MTU and through lost answers', async () => {
    const { ring, session } = await opened({ attMtu: 23 });
    const image = makeImage([2, 0, 0], 3000);
    ring.firmware.dropAnswers = 0;
    const done = updateFirmware(session, image, {
      requestTimeoutMs: 150,
      onProgress: (p) => {
        if (p.stage === 'upload' && p.sentBytes > 0 && ring.firmware.dropAnswers === 0 && !lost) {
          lost = true;
          ring.firmware.dropAnswers = 2; // two answers in a row vanish: the piece is sent again
        }
      },
    });
    let lost = false;
    const result = await done;
    expect(lost).toBe(true);
    expect(result.slots[0]).toMatchObject({ version: '2.0.0', confirmed: true });
    expect(Math.max(...ring.firmware.writes)).toBe(20);
    await session.close();
  });

  it('continues an upload of the same file that was cut off', async () => {
    const { ring, session } = await opened();
    const image = makeImage([3, 0, 0], 12_000);
    const client = new SmpClient(await ring.smp());
    await client.negotiate();
    await expect(
      client.upload(image, sha256(image), (sent) => {
        if (sent > 4000) throw new Error('interrupted');
      }),
    ).rejects.toThrow('interrupted');
    const before = ring.firmware.requests.filter((r) => r === '1/1').length;
    const result = await updateFirmware(session, image);
    expect(result.slots[0]?.version).toBe('3.0.0');
    // One request to learn where to continue, then only the rest.
    expect(ring.firmware.requests.filter((r) => r === '1/1').length - before).toBeLessThan(Math.ceil(image.length / 2379) + 1);
    await session.close();
  });

  it('reports a new image that does not start', async () => {
    const { ring, session } = await opened();
    ring.firmware.newImageFails = true;
    const failure = await updateFirmware(session, makeImage([1, 2, 0])).catch((error: unknown) => error);
    expect(failure).toBeInstanceOf(FirmwareUpdateError);
    expect((failure as FirmwareUpdateError).stage).toBe('confirm');
    expect((failure as FirmwareUpdateError).message).toMatch(/back on its previous firmware/);
    expect(session.info?.fwVersion).toBe('1.0.0');
    expect(session.isConnected).toBe(true);
    await session.close();
  });

  it('reports a new image that runs but does not confirm itself', async () => {
    const { ring, session } = await opened();
    ring.firmware.newImageStaysUnconfirmed = true;
    const failure = await updateFirmware(session, makeImage([1, 2, 0]), { confirmTimeoutMs: 700 }).catch((error: unknown) => error);
    expect((failure as FirmwareUpdateError).stage).toBe('confirm');
    expect((failure as FirmwareUpdateError).message).toMatch(/has not confirmed it/);
    await session.close();
  });

  it('stops before sending anything when the update cannot work', async () => {
    const image = makeImage([1, 2, 0]);
    const { ring, session } = await opened();
    const refused = async (run: Promise<unknown>): Promise<string> => {
      const error = await run.catch((e: unknown) => e);
      expect(error).toBeInstanceOf(FirmwareUpdateError);
      expect((error as FirmwareUpdateError).stage).toBe('prepare');
      return (error as Error).message;
    };
    expect(await refused(updateFirmware(session, new Uint8Array(100)))).toMatch(/not a signed MCUboot image/);
    expect(await refused(updateFirmware(session, image, { expectedHash: '00'.repeat(32) }))).toMatch(/image hash differs/);
    expect(ring.firmware.requests).toEqual([]);

    const manual = new RingSession(new SimulatedRing(), { reconnect: null, clockSync: false });
    await manual.open();
    expect(manual.reconnects).toBe(false);
    expect(session.reconnects).toBe(true);
    expect(await refused(updateFirmware(manual, image))).toMatch(/must reconnect by itself/);
    await manual.close();

    const closed = new RingSession(new SimulatedRing(), FAST);
    expect(await refused(updateFirmware(closed, image))).toMatch(/not connected/);

    // A transport of another Bluetooth stack that has no update channel.
    const inner = new SimulatedRing();
    const plain = Object.create(inner) as Transport & { smp?: unknown };
    Object.defineProperty(plain, 'smp', { value: undefined });
    for (const key of ['onPacket', 'onDisconnect'] as const) {
      Object.defineProperty(plain, key, { get: () => inner[key], set: (value) => void (inner[key] = value) });
    }
    const bare = new RingSession(plain, FAST);
    await bare.open();
    await expect(updateFirmware(bare, image)).rejects.toBeInstanceOf(Unsupported);
    await expect(readImageSlots(bare)).rejects.toBeInstanceOf(Unsupported);
    await bare.close();
    await session.close();
  });

  it('takes turns with a reading of the slots that is under way', async () => {
    const { ring, session } = await opened();
    const image = makeImage([1, 5, 0]);
    // The page shows the slots, and the user starts the update before that reading is done.
    const shown = [readImageSlots(session), readImageSlots(session)];
    const during: unknown[] = [];
    let asked = false;
    const result = await updateFirmware(session, image, {
      onProgress: (progress) => {
        if (progress.stage !== 'upload' || asked) return;
        asked = true;
        during.push(readImageSlots(session).catch((error: unknown) => error));
      },
    });
    expect(result.image.version).toBe('1.5.0');
    for (const slots of await Promise.all(shown)) expect(slots[0]).toMatchObject({ version: '1.0.0', active: true });
    expect(await during[0]).toBeInstanceOf(RingBusy);
    // Both readings were answered before the update's first request went out.
    expect(ring.firmware.requests.slice(0, 4)).toEqual(['1/0', '1/0', '1/0', '0/0']);
    expect((await readImageSlots(session))[0]).toMatchObject({ version: '1.5.0', confirmed: true });
    await session.close();
  });

  it('runs one update at a time on a session', async () => {
    const { session } = await opened();
    const first = updateFirmware(session, makeImage([1, 3, 0]));
    await expect(updateFirmware(session, makeImage([1, 4, 0]))).rejects.toThrow(/Another firmware update is running/);
    expect((await first).image.version).toBe('1.3.0');
    await session.close();
  });
});

describe('Web Bluetooth', () => {
  it('asks for the update service when the user chooses a ring', async () => {
    let asked: unknown;
    const api: BluetoothLike = {
      requestDevice: async (options) => {
        asked = options;
        return { id: 'x', addEventListener: () => {} };
      },
    };
    Object.defineProperty(globalThis, 'navigator', { value: { bluetooth: api }, configurable: true });
    try {
      await requestRing();
    } finally {
      Reflect.deleteProperty(globalThis, 'navigator');
    }
    expect((asked as { optionalServices: string[] }).optionalServices).toContain(SMP_UUIDS.service);
  });

  it('carries the update channel over the SMP characteristic', async () => {
    const ring = new SimulatedRing({ attMtu: 64 });
    await ring.connect();
    const inner = await ring.smp();
    const listeners = new Set<() => void>();
    const log: string[] = [];
    const char = {
      uuid: SMP_UUIDS.characteristic.toUpperCase(),
      value: null as DataView | null,
      readValue: async () => new DataView(new ArrayBuffer(0)),
      writeValueWithResponse: async () => {},
      writeValueWithoutResponse: async (value: ArrayBuffer) => inner.write(new Uint8Array(value)),
      startNotifications: async () => void log.push('start'),
      stopNotifications: async () => void log.push('stop'),
      addEventListener: (_type: string, listener: () => void) => void listeners.add(listener),
      removeEventListener: (_type: string, listener: () => void) => void listeners.delete(listener),
    };
    inner.onData = (data) => {
      char.value = new DataView(data.buffer, data.byteOffset, data.byteLength);
      for (const listener of [...listeners]) listener();
    };
    const info = { uuid: 'f3a10006-5b2e-4c7d-9a6f-1e8c2d4b7a90' };
    const server = {
      connect: async () => server,
      disconnect: () => {},
      getPrimaryService: async (service: string) => {
        if (service === 'missing') throw new Error('SecurityError: Origin is not allowed to access the service.');
        return { getCharacteristics: async () => (service === SMP_UUIDS.service ? [char] : [{ ...char, ...info }]) };
      },
    };
    const transport = new WebBluetoothTransport({ id: 'dev', gatt: server, addEventListener: () => {} });
    await expect(transport.smp()).rejects.toThrow(/disconnected/);
    await transport.connect();
    const channel = await transport.smp();
    expect(channel.maxWriteLength).toBeUndefined();
    const client = new SmpClient(channel);
    await client.negotiate();
    expect(client.maxWrite).toBe(61);
    expect((await client.imageSlots())[0]?.active).toBe(true);
    await channel.close();
    expect(log).toEqual(['start', 'stop']);
    expect(listeners.size).toBe(0);

    // Two channels share the characteristic's notifications: closing one leaves the other its answers.
    log.length = 0;
    const first = await transport.smp();
    const second = await transport.smp();
    expect((await new SmpClient(first).imageSlots())[0]?.active).toBe(true);
    await first.close();
    expect(log).toEqual(['start']);
    const still = new SmpClient(second, { timeoutMs: 200 });
    await still.negotiate();
    expect([still.maxWrite, still.bufferSize]).toEqual([61, 2475]);
    await second.close();
    await second.close();
    expect(log).toEqual(['start', 'stop']);
    expect(listeners.size).toBe(0);
  });
});
