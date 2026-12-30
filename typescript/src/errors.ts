// Errors thrown by the SDK. All derive from RingError.
//
// Arguments that fail validation before anything is sent are reported with
// the standard RangeError instead.
import { formatProtocolRange, formatProtocolVersion } from './version.js';

/** Base class of every SDK error. */
export class RingError extends Error {
  constructor(message: string) {
    super(message);
    this.name = new.target.name;
  }
}

/** No ring answered, or the user dismissed the device chooser. */
export class RingNotFound extends RingError {}

/** The connection was lost or closed. Commands in flight are failed, never retried. */
export class RingDisconnected extends RingError {}

/** The device found on reconnect, or after connecting, has another serial number. */
export class RingIdentityChanged extends RingError {}

/**
 * The ring speaks a protocol version outside the range this SDK supports.
 *
 * `upgrade` names the side that is behind. `device` is the ring's version and
 * `supported` the accepted range, both as dotted text ("0.2.0", "0.1.x");
 * `deviceWire` and `supportedWire` are the same as the numbers used on the
 * wire (200, [100, 199]).
 */
export class ProtocolMismatch extends RingError {
  readonly deviceWire: number;
  readonly supportedWire: readonly [number, number];
  readonly device: string;
  readonly supported: string;
  readonly upgrade: 'firmware' | 'sdk';

  constructor(device: number, supported: readonly [number, number]) {
    const [low, high] = supported;
    const upgrade = device < low ? 'firmware' : 'sdk';
    const advice = upgrade === 'firmware' ? 'update the firmware' : 'update the SDK';
    super(
      `Protocol mismatch: ring speaks protocol ${formatProtocolVersion(device)}, ` +
        `this SDK supports ${formatProtocolRange(low, high)}: ${advice}.`,
    );
    this.deviceWire = device;
    this.supportedWire = [low, high];
    this.device = formatProtocolVersion(device);
    this.supported = formatProtocolRange(low, high);
    this.upgrade = upgrade;
  }
}

/** The connected ring does not provide the requested feature. */
export class Unsupported extends RingError {}

/** The ring did not answer in time. */
export class RingTimeoutError extends RingError {
  /**
   * Where a command got stuck: 'write' when the link never confirmed that the
   * ring took the command, 'reply' when it did and the ring's answer did not
   * come. Undefined for timeouts that are not a command's.
   */
  readonly stage?: 'write' | 'reply';

  constructor(message: string, stage?: 'write' | 'reply') {
    super(message);
    this.stage = stage;
  }
}

/** The ring rejected a command. `status` is the wire AckStatus value. */
export class RingCommandError extends RingError {
  readonly status: number;
  readonly detail: string;

  constructor(status: number, detail: string) {
    super(`Device rejected command (${status}): ${detail}`);
    this.status = status;
    this.detail = detail;
  }
}

/** A second IMU stream was requested while one owns the session. */
export class RingBusy extends RingError {}

/** Where a firmware update stopped. */
export type FirmwareUpdateStage = 'prepare' | 'upload' | 'verify' | 'activate' | 'reboot' | 'confirm';

/**
 * A firmware update did not complete. `stage` says how far it got: up to and
 * including `activate` the ring still runs the firmware it had and nothing
 * will change at its next reset; in `reboot` and `confirm` it may be running
 * either image, so read its version again.
 */
export class FirmwareUpdateError extends RingError {
  readonly stage: FirmwareUpdateStage;

  constructor(stage: FirmwareUpdateStage, message: string) {
    super(`Firmware update failed (${stage}): ${message}`);
    this.stage = stage;
  }
}
