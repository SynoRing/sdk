// Protocol constants: GATT UUIDs and the supported protocol version range.
//
// Additive protocol changes raise the patch number, so an SDK built for 0.1.z
// works with every 0.1.x ring.
import { ProtocolMismatch } from './errors.js';
import { PROTO_VERSION } from './gen/meta.js';
import { formatProtocolVersion } from './version.js';

export { PROTO_VERSION };
export { formatProtocolRange, formatProtocolVersion } from './version.js';

/** The protocol version this SDK is built for, for display. The wire value is PROTO_VERSION. */
export const PROTOCOL_VERSION: string = formatProtocolVersion(PROTO_VERSION);

/**
 * Oldest and newest device protocol versions this SDK talks to, inclusive, as
 * wire values: every 0.1.x.
 */
export const MIN_PROTO_VERSION = 100;
export const MAX_PROTO_VERSION = 199;

const BASE = '-5b2e-4c7d-9a6f-1e8c2d4b7a90';
const uuid = (n: number): string => `f3a100${n.toString(16).padStart(2, '0')}${BASE}`;

/** Channel name to characteristic UUID; `service` is the advertised service. */
export const RING_UUIDS = {
  service: uuid(0),
  imu: uuid(1),
  status: uuid(2),
  command: uuid(3),
  event: uuid(4),
  touch: uuid(5),
  info: uuid(6),
} as const;

/**
 * The ring's firmware update service: MCUmgr SMP over Bluetooth, one
 * characteristic (zephyr/mgmt/mcumgr/transport/smp_bt.h).
 */
export const SMP_UUIDS = {
  service: '8d53dc1d-1db7-4cd3-868b-8a527460aa84',
  characteristic: 'da2e7828-fbce-4e01-ae9e-261174997c48',
} as const;

/** The only thing discovery matches on. The advertised name is for display only. */
export const SERVICE_UUID: string = RING_UUIDS.service;

/** Throw ProtocolMismatch unless the device's wire version is supported. */
export function checkProtocolVersion(deviceVersion: number): void {
  if (!(MIN_PROTO_VERSION <= deviceVersion && deviceVersion <= MAX_PROTO_VERSION)) {
    throw new ProtocolMismatch(deviceVersion, [MIN_PROTO_VERSION, MAX_PROTO_VERSION]);
  }
}
