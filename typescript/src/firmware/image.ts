// The MCUboot image format (bootutil/image.h): what the ring's updater takes
// and what a release ships as `synoring-<board>-<version>.bin`.
import { FirmwareUpdateError } from '../errors.js';
import { hex, sha256 } from './sha256.js';

const MAGIC = 0x96f3b83d;
const HEADER_SIZE = 32;
const TLV_INFO_MAGICS = [0x6907, 0x6908]; // unprotected, protected
const TLV_SHA256 = 0x10;

export interface FirmwareImage {
  /** The version in the image header, such as "0.2.0". A release suffix (-rc1) is not part of it. */
  version: string;
  /** The header's build number. */
  build: number;
  /**
   * The image's SHA-256 record as hexadecimal text: what the ring reports
   * for the image in each slot, and `ota.image_hash` in a release manifest.
   */
  hash: string;
  /** Length of the file in bytes. */
  size: number;
}

/**
 * Read and check a signed MCUboot application image.
 *
 * Throws a FirmwareUpdateError (stage `prepare`) when the bytes are not such
 * an image, are cut short, or do not match the hash they carry. The signature
 * is not checked here: the ring's bootloader does that.
 */
export function readFirmwareImage(data: Uint8Array): FirmwareImage {
  const fail = (reason: string): never => {
    throw new FirmwareUpdateError('prepare', reason);
  };
  if (data.length < HEADER_SIZE) fail('The file is too short to be a firmware image.');
  const view = new DataView(data.buffer, data.byteOffset, data.byteLength);
  if (view.getUint32(0, true) !== MAGIC) fail('The file is not a signed MCUboot image (.bin).');
  const headerSize = view.getUint16(8, true);
  const protectedSize = view.getUint16(10, true);
  const imageSize = view.getUint32(12, true);
  const hashed = headerSize + imageSize + protectedSize;
  if (hashed > data.length) fail('The firmware image is cut short.');

  let recorded: Uint8Array | null = null;
  let offset = headerSize + imageSize;
  while (offset + 4 <= data.length) {
    const total = view.getUint16(offset + 2, true);
    if (!TLV_INFO_MAGICS.includes(view.getUint16(offset, true)) || total < 4) break;
    let entry = offset + 4;
    while (entry + 4 <= Math.min(offset + total, data.length)) {
      const length = view.getUint16(entry + 2, true);
      if (view.getUint16(entry, true) === TLV_SHA256 && length === 32 && entry + 36 <= data.length) {
        recorded = data.subarray(entry + 4, entry + 36);
      }
      entry += 4 + length;
    }
    offset += total;
  }
  if (!recorded) return fail('The firmware image carries no SHA-256 record.');
  const hash = hex(sha256(data.subarray(0, hashed)));
  if (hash !== hex(recorded)) fail('The firmware image is damaged: its contents do not match its SHA-256 record.');
  return {
    version: `${view.getUint8(20)}.${view.getUint8(21)}.${view.getUint16(22, true)}`,
    build: view.getUint32(24, true),
    hash,
    size: data.length,
  };
}
