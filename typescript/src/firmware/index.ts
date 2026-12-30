// Firmware update over the ring's Bluetooth link, and the release manifest
// that says which firmware to install.
//
//     import { updateFirmware, parseFirmwareManifest, firmwareOffer, checkFirmwareDownload,
//              LATEST_MANIFEST_URL } from '@synolabs/ringsdk/firmware';
//
//     const manifest = parseFirmwareManifest(await (await fetch(LATEST_MANIFEST_URL)).text());
//     const offer = firmwareOffer(manifest, session.info, [MIN_PROTO_VERSION, MAX_PROTO_VERSION]);
//     if (offer.state === 'available') {
//       const image = new Uint8Array(await (await fetch(offer.image.ota.url)).arrayBuffer());
//       checkFirmwareDownload(image, offer.image.ota);
//       await updateFirmware(session, image, { onProgress: (p) => console.log(p.stage, p.sentBytes) });
//     }
//
// The two downloads need a place that may fetch from github.com: release
// files are served without CORS headers, so a web page cannot. In Electron,
// download in the main process and hand the bytes to the renderer.
import { FirmwareUpdateError, RingError, Unsupported, type FirmwareUpdateStage } from '../errors.js';
import type { RingSession } from '../session.js';
import type { SmpChannel } from '../transport.js';
import { readFirmwareImage, type FirmwareImage } from './image.js';
import { sha256 } from './sha256.js';
import { SmpClient, SmpError, type ImageSlot } from './smp.js';

export { readFirmwareImage, type FirmwareImage } from './image.js';
export {
  LATEST_MANIFEST_URL,
  MANIFEST_SCHEMA,
  checkFirmwareDownload,
  compareFirmwareVersions,
  firmwareOffer,
  parseFirmwareManifest,
  type FirmwareFile,
  type FirmwareManifest,
  type FirmwareManifestImage,
  type FirmwareOffer,
} from './manifest.js';
export { SmpClient, SmpError, type ImageSlot, type SmpClientOptions } from './smp.js';
export { hex, sha256 } from './sha256.js';

export interface FirmwareUpdateProgress {
  stage: FirmwareUpdateStage;
  /** Bytes of the image the ring holds; 0 before the upload. */
  sentBytes: number;
  totalBytes: number;
}

export interface FirmwareUpdateOptions {
  /** Called at each change of stage and after each piece of the upload. */
  onProgress?: (progress: FirmwareUpdateProgress) => void;
  /**
   * The hash the image must have (`ota.imageHash` of the release manifest).
   * The update stops before anything is sent when the image has another.
   */
  expectedHash?: string;
  /** How long the ring may take to restart, reconnect and confirm the new image, milliseconds. Default 90 000. */
  confirmTimeoutMs?: number;
  /** How long the ring may take to answer one request, milliseconds. Default 10 000. */
  requestTimeoutMs?: number;
}

export interface FirmwareUpdateResult {
  /** The image that is now running. */
  image: FirmwareImage;
  /** The ring's slots after the update. */
  slots: ImageSlot[];
  /** The ring was already running this image: nothing was sent. */
  alreadyCurrent: boolean;
}

const sleep = (ms: number): Promise<void> => new Promise((resolve) => setTimeout(resolve, ms));
const updating = new WeakSet<RingSession>();

async function openChannel(session: RingSession): Promise<SmpChannel> {
  if (!session.isConnected) throw new RingError('The ring is not connected.');
  if (typeof session.transport.smp !== 'function') {
    throw new Unsupported('This transport does not give access to the firmware update service.');
  }
  return session.transport.smp();
}

/**
 * The image in each of the ring's slots: which one runs, and whether it is
 * confirmed. Slot 0 holds the running firmware, slot 1 the previous one or an
 * update on its way in.
 */
export async function readImageSlots(session: RingSession, options: { timeoutMs?: number } = {}): Promise<ImageSlot[]> {
  const channel = await openChannel(session);
  try {
    return await new SmpClient(channel, options).imageSlots();
  } finally {
    await channel.close().catch(() => {});
  }
}

/**
 * Install a firmware image on the ring: upload it, have it started on trial,
 * restart the ring, and wait until the ring is back and has confirmed it.
 *
 * `image` is the signed update image of a release (`ota` in the manifest).
 * The session must be open and must reconnect by itself, which is its
 * default. The ring restarts once, so the session reports a disconnection and
 * a new connection, and `session.info` then carries the new version. Keep the
 * ring on its charger and in range meanwhile.
 *
 * Rejects with a FirmwareUpdateError whose `stage` says how far it got. A
 * failed update never leaves the ring without firmware: until the restart it
 * keeps running what it had, and an image that does not start or does not
 * confirm itself is replaced by the previous one at the following reset.
 */
export async function updateFirmware(
  session: RingSession,
  image: Uint8Array,
  options: FirmwareUpdateOptions = {},
): Promise<FirmwareUpdateResult> {
  let stage: FirmwareUpdateStage = 'prepare';
  let sentBytes = 0;
  const report = (next: FirmwareUpdateStage): void => {
    stage = next;
    options.onProgress?.({ stage, sentBytes, totalBytes: image.length });
  };
  const fail = (message: string): never => {
    throw new FirmwareUpdateError(stage, message);
  };

  const parsed = readFirmwareImage(image);
  if (options.expectedHash && options.expectedHash.toLowerCase() !== parsed.hash) {
    fail('The image is not the one the release manifest describes (its image hash differs).');
  }
  if (!session.reconnects) fail('The session must reconnect by itself (the `reconnect` option), because the ring restarts.');
  if (updating.has(session)) fail('Another firmware update is running on this session.');
  updating.add(session);
  let dropped = false;
  let reconnectError: Error | null = null;
  const stopListening = session.on('connection', (event) => {
    if (event.type === 'disconnected') dropped = true;
    if (event.type === 'failed') reconnectError = event.error;
  });
  try {
    report('prepare');
    const channel = await openChannel(session);
    try {
      const client = new SmpClient(channel, { timeoutMs: options.requestTimeoutMs });
      const before = await client.imageSlots();
      if (before.some((slot) => slot.active && slot.confirmed && slot.hash === parsed.hash)) {
        return { image: parsed, slots: before, alreadyCurrent: true };
      }
      await client.negotiate();

      report('upload');
      await client.upload(image, sha256(image), (sent) => {
        sentBytes = sent;
        report('upload');
      });

      report('verify');
      const uploaded = await client.imageSlots();
      if (!uploaded.some((slot) => !slot.active && slot.hash === parsed.hash)) {
        fail("The image in the ring's spare slot is not the one that was sent.");
      }

      report('activate');
      await client.markForTest(Uint8Array.from(parsed.hash.match(/../g)!, (byte) => parseInt(byte, 16)));

      report('reboot');
      dropped = false;
      await client.reset();
    } finally {
      await channel.close().catch(() => {});
    }
    for (const limit = performance.now() + 20_000; !dropped; await sleep(100)) {
      if (performance.now() > limit) fail('The ring did not restart.');
    }

    report('confirm');
    const timeoutMs = options.confirmTimeoutMs ?? 90_000;
    for (const limit = performance.now() + timeoutMs; ; await sleep(500)) {
      if (reconnectError) fail(`The ring restarted, but the connection could not be made again: ${String(reconnectError)}`);
      let state = 'has not come back';
      if (session.isConnected) {
        try {
          const slots = await readImageSlots(session, { timeoutMs: options.requestTimeoutMs });
          const active = slots.find((slot) => slot.active);
          if (active && active.hash === parsed.hash && active.confirmed) {
            return { image: parsed, slots, alreadyCurrent: false };
          }
          if (active && active.hash !== parsed.hash) {
            fail('The ring is back on its previous firmware: the new image did not start.');
          }
          state = 'runs the new image but has not confirmed it; it returns to the previous one at its next restart';
        } catch (error) {
          if (error instanceof FirmwareUpdateError) throw error;
          // The link may have dropped again; look once more.
        }
      }
      if (performance.now() > limit) fail(`After ${Math.round(timeoutMs / 1000)} s the ring ${state}.`);
    }
  } catch (error) {
    if (error instanceof FirmwareUpdateError || error instanceof Unsupported) throw error;
    if (error instanceof SmpError || error instanceof RingError) {
      throw new FirmwareUpdateError(stage, error.message);
    }
    throw error;
  } finally {
    stopListening();
    updating.delete(session);
  }
}
