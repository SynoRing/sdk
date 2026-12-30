// @synolabs/ringsdk: TypeScript SDK for the SynoRing smart ring (IMU, orientation and
// touch strip over Bluetooth Low Energy).
//
//     import { RingSession } from '@synolabs/ringsdk';
//     import { WebBluetoothTransport } from '@synolabs/ringsdk/web-bluetooth';
//
//     const session = new RingSession(await WebBluetoothTransport.request());
//     session.on('imu', (batch) => console.log(batch.samples[0]?.accelG));
//     await session.open();
//     await session.startImuStream('realtime', { orientation: true });
//
// This entry point runs wherever JavaScript does: it uses neither DOM nor
// Node.js APIs. `@synolabs/ringsdk/web-bluetooth` is the browser
// transport and `@synolabs/ringsdk/sim` a simulated ring for apps and tests without hardware.

export * from './errors.js';
export * from './types.js';
export {
  MAX_PROTO_VERSION,
  MIN_PROTO_VERSION,
  PROTOCOL_VERSION,
  PROTO_VERSION,
  RING_UUIDS,
  SERVICE_UUID,
  SMP_UUIDS,
  checkProtocolVersion,
  formatProtocolRange,
  formatProtocolVersion,
} from './protocol.js';
export type { NotifyChannel, Packet, ReadChannel, SmpChannel, Transport } from './transport.js';
export { Quaternion, Tare } from './orientation.js';
export { DeviceClock } from './clock.js';
export type { Diagnostics } from './diagnostics.js';
export { RingSession } from './session.js';
export type { NamedProfile, SessionEvents, SessionOptions } from './session.js';

/** Version of this package. */
export const VERSION = '0.2.1';
