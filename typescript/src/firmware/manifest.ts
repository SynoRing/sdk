// The manifest of a firmware release (`manifest.json` of a release of
// SynoRing/ring-firmware): which update image is for which ring, where it is
// and what it must hash to.
import { FirmwareUpdateError, RingError } from '../errors.js';
import { hex, sha256 } from './sha256.js';

/** Where the manifest of the latest release always is. */
export const LATEST_MANIFEST_URL = 'https://github.com/SynoRing/ring-firmware/releases/latest/download/manifest.json';

/** The manifest layout this SDK reads. */
export const MANIFEST_SCHEMA = 1;

export interface FirmwareFile {
  file: string;
  url: string;
  size: number;
  /** SHA-256 of the file, hexadecimal. */
  sha256: string;
}

export interface FirmwareManifestImage {
  board: string;
  /** `DeviceInfo.model` of the rings this image is for. */
  model: string;
  /** `DeviceInfo.hwRevision` values of the rings this image is for. */
  hwRevisions: string[];
  /** The update image, with the hash the ring reports for it once installed. */
  ota: FirmwareFile & { imageHash: string };
}

export interface FirmwareManifest {
  schema: number;
  /** What a ring running this release reports as `DeviceInfo.fwVersion`. */
  version: string;
  tag: string;
  prerelease: boolean;
  /** Release time, ISO 8601. */
  date: string;
  /** `DeviceInfo.protoVersion` of this release, as text and as the wire number. */
  protocol: { version: string; wire: number };
  /** Page with the release notes. */
  notes: string;
  images: FirmwareManifestImage[];
}

function text(value: unknown, name: string): string {
  if (typeof value !== 'string' || !value) throw new RingError(`Firmware manifest: "${name}" is missing.`);
  return value;
}

function count(value: unknown, name: string): number {
  if (typeof value !== 'number' || !Number.isSafeInteger(value) || value < 0) {
    throw new RingError(`Firmware manifest: "${name}" is missing.`);
  }
  return value;
}

function digest(value: unknown, name: string): string {
  const hash = text(value, name).toLowerCase();
  if (!/^[0-9a-f]{64}$/.test(hash)) throw new RingError(`Firmware manifest: "${name}" is not a SHA-256.`);
  return hash;
}

function record(value: unknown, name: string): Record<string, unknown> {
  if (typeof value !== 'object' || value === null || Array.isArray(value)) {
    throw new RingError(`Firmware manifest: "${name}" is missing.`);
  }
  return value as Record<string, unknown>;
}

/**
 * Check a manifest, given as JSON text or as the parsed value, and return it
 * with the fields this SDK uses. Unknown fields are ignored. Throws a
 * RingError when it is not a manifest, or has a `schema` newer than this SDK
 * reads: the application needs an update before it can update rings.
 */
export function parseFirmwareManifest(input: string | unknown): FirmwareManifest {
  let raw: unknown = input;
  if (typeof input === 'string') {
    try {
      raw = JSON.parse(input);
    } catch {
      throw new RingError('Firmware manifest: not JSON.');
    }
  }
  const root = record(raw, 'manifest');
  const schema = count(root.schema, 'schema');
  if (schema !== MANIFEST_SCHEMA) {
    throw new RingError(
      `Firmware manifest: layout ${schema} is not supported (this SDK reads ${MANIFEST_SCHEMA}). Update the application.`,
    );
  }
  const protocol = record(root.protocol, 'protocol');
  if (!Array.isArray(root.images)) throw new RingError('Firmware manifest: "images" is missing.');
  return {
    schema,
    version: text(root.version, 'version'),
    tag: text(root.tag, 'tag'),
    prerelease: root.prerelease === true,
    date: typeof root.date === 'string' ? root.date : '',
    protocol: { version: text(protocol.version, 'protocol.version'), wire: count(protocol.wire, 'protocol.wire') },
    notes: typeof root.notes === 'string' ? root.notes : '',
    images: root.images.map((entry: unknown, i: number) => {
      const image = record(entry, `images[${i}]`);
      const ota = record(image.ota, `images[${i}].ota`);
      if (!Array.isArray(image.hw_revisions) || !image.hw_revisions.every((r) => typeof r === 'string')) {
        throw new RingError(`Firmware manifest: "images[${i}].hw_revisions" is missing.`);
      }
      return {
        board: text(image.board, `images[${i}].board`),
        model: text(image.model, `images[${i}].model`),
        hwRevisions: image.hw_revisions as string[],
        ota: {
          file: text(ota.file, `images[${i}].ota.file`),
          url: text(ota.url, `images[${i}].ota.url`),
          size: count(ota.size, `images[${i}].ota.size`),
          sha256: digest(ota.sha256, `images[${i}].ota.sha256`),
          imageHash: digest(ota.image_hash, `images[${i}].ota.image_hash`),
        },
      };
    }),
  };
}

/**
 * Compare two firmware versions as the ring reports them ("0.2.0",
 * "0.3.0-rc1"): negative when `a` is older than `b`, zero when they are the
 * same, positive when `a` is newer. A version with a suffix is older than the
 * same numbers without one, as in semantic versioning. Text that is not a
 * version counts as older than any version.
 */
export function compareFirmwareVersions(a: string, b: string): number {
  const parse = (version: string): { numbers: number[]; suffix: string } | null => {
    const match = /^v?(\d+)\.(\d+)\.(\d+)(?:-([0-9A-Za-z.-]+))?(?:\+.*)?$/.exec(version.trim());
    return match && { numbers: [Number(match[1]), Number(match[2]), Number(match[3])], suffix: match[4] ?? '' };
  };
  const x = parse(a);
  const y = parse(b);
  if (!x || !y) return x ? 1 : y ? -1 : 0;
  for (let i = 0; i < 3; i += 1) {
    if (x.numbers[i] !== y.numbers[i]) return x.numbers[i]! - y.numbers[i]!;
  }
  if (x.suffix === y.suffix) return 0;
  if (!x.suffix) return 1;
  if (!y.suffix) return -1;
  const p = x.suffix.split('.');
  const q = y.suffix.split('.');
  for (let i = 0; i < Math.max(p.length, q.length); i += 1) {
    const s = p[i];
    const t = q[i];
    if (s === undefined) return -1;
    if (t === undefined) return 1;
    if (s === t) continue;
    const numeric = /^\d+$/;
    if (numeric.test(s) && numeric.test(t)) return Number(s) - Number(t);
    if (numeric.test(s)) return -1;
    if (numeric.test(t)) return 1;
    return s < t ? -1 : 1;
  }
  return 0;
}

/** What a manifest means for one ring. */
export type FirmwareOffer =
  /** The release is newer than what the ring runs and this SDK can talk to it afterwards. */
  | { state: 'available'; image: FirmwareManifestImage; version: string }
  /** The ring already runs this release or a newer build. */
  | { state: 'current' }
  /** The release has no image for this ring's model and hardware revision. */
  | { state: 'unsupported-ring' }
  /**
   * The release speaks a protocol this SDK does not: installing it would cut
   * this application off from the ring. Update the application first.
   */
  | { state: 'unsupported-protocol'; version: string; protocol: string };

/**
 * Decide whether a manifest offers an update for a ring. `ring` is the
 * session's `info`; `supported` the range of protocol wire numbers the
 * application speaks (`[MIN_PROTO_VERSION, MAX_PROTO_VERSION]` of this SDK).
 */
export function firmwareOffer(
  manifest: FirmwareManifest,
  ring: { model: string; hwRevision: string; fwVersion: string },
  supported: readonly [number, number],
): FirmwareOffer {
  const image = manifest.images.find((entry) => entry.model === ring.model && entry.hwRevisions.includes(ring.hwRevision));
  if (!image) return { state: 'unsupported-ring' };
  if (compareFirmwareVersions(manifest.version, ring.fwVersion) <= 0) return { state: 'current' };
  if (manifest.protocol.wire < supported[0] || manifest.protocol.wire > supported[1]) {
    return { state: 'unsupported-protocol', version: manifest.version, protocol: manifest.protocol.version };
  }
  return { state: 'available', image, version: manifest.version };
}

/**
 * Check a downloaded file against its manifest entry. Throws a
 * FirmwareUpdateError (stage `prepare`) when the size or the SHA-256 differs:
 * the download is incomplete or is not the released file.
 */
export function checkFirmwareDownload(data: Uint8Array, file: FirmwareFile): void {
  if (data.length !== file.size) {
    throw new FirmwareUpdateError('prepare', `${file.file} is ${data.length} bytes; the release says ${file.size}.`);
  }
  if (hex(sha256(data)) !== file.sha256.toLowerCase()) {
    throw new FirmwareUpdateError('prepare', `${file.file} does not match the SHA-256 in the release manifest.`);
  }
}
