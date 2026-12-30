# @synolabs/ringsdk (TypeScript)

TypeScript SDK for the SynoRing smart ring: accelerometer, gyroscope, on-device
orientation and the capacitive touch strip, over Bluetooth Low Energy.

It is built for protocol version 0.1.1 and works with every ring that speaks
protocol 0.1.x, which is what the public firmware does.

## Install

```
npm install @synolabs/ringsdk
```

From a checkout of this repository: `cd typescript && pnpm install && pnpm build`.

The package is ES modules only and ships its type declarations. Its one
runtime dependency is [`@bufbuild/protobuf`](https://github.com/bufbuild/protobuf-es).

| Import | Contents | Needs |
| --- | --- | --- |
| `@synolabs/ringsdk` | `RingSession`, data models, errors, `Quaternion`, `Tare`, `DeviceClock`, protocol constants | any JavaScript runtime: no DOM or Node.js APIs |
| `@synolabs/ringsdk/web-bluetooth` | `WebBluetoothTransport`, `requestRing`, `rememberedRing`, `bluetoothAvailable` | Web Bluetooth: Chrome or Edge on desktop and Android, or Electron |
| `@synolabs/ringsdk/sim` | `SimulatedRing`, a ring in memory that speaks the real wire format | any JavaScript runtime |
| `@synolabs/ringsdk/firmware` | `updateFirmware`, `readImageSlots`, the release manifest (`parseFirmwareManifest`, `firmwareOffer`, `checkFirmwareDownload`) | any JavaScript runtime; the transport must offer the update channel |
| `@synolabs/ringsdk/codec` | encode commands, decode notifications | any JavaScript runtime |
| `@synolabs/ringsdk/diagnostics` | types and helpers for the unstable diagnostic tier | any JavaScript runtime |
| `@synolabs/ringsdk/dump` | the frame-dump tool as functions | any JavaScript runtime |
| `@synolabs/ringsdk/proto` | generated protobuf bindings of `synoring.proto` | any JavaScript runtime |

To talk to a ring from another Bluetooth stack (a native module, a WebSocket
bridge), implement the `Transport` interface and hand it to `RingSession`.

## Quick start: browser or Electron

```ts
import { RingSession } from '@synolabs/ringsdk';
import { WebBluetoothTransport } from '@synolabs/ringsdk/web-bluetooth';

button.onclick = async () => {
  // Opens the browser's device chooser, filtered by the SynoRing service UUID.
  const transport = await WebBluetoothTransport.request();
  const session = new RingSession(transport);

  session.on('imu', (batch) => {
    for (const sample of batch.samples) {
      console.log(sample.accelG, sample.gyroDps, sample.orientation?.toEuler());
    }
  });
  session.on('touch', (frame) => console.log(frame.position, frame.sensors));

  await session.open();
  console.log(session.info?.serial, session.status?.battery.percent);

  await session.enableNotifications('touch');
  await session.startImuStream('realtime', { orientation: true });
};
```

`sample.accelG` is in g, `sample.gyroDps` in degrees per second,
`sample.orientation` a `Quaternion` (`w`, `x`, `y`, `z`) or `null`,
`sample.qvarMv` the Qvar reading in millivolts or `null`. `sample.tHostMs` is
the sample time on the host clock (`Date.now()` scale, fractional),
`sample.tDevUs` the device time in microseconds.

Web Bluetooth needs a secure context (HTTPS or `localhost`), and
`WebBluetoothTransport.request()` must be called from a user gesture such as a
click.

To use a device you already hold, pass it in:

```ts
import { WebBluetoothTransport, rememberedRing, requestRing } from '@synolabs/ringsdk/web-bluetooth';

const device = (await rememberedRing(savedDeviceId)) ?? (await requestRing());
const transport = new WebBluetoothTransport(device);
```

`rememberedRing(id)` returns a ring this origin was allowed to use before,
without asking again, where the browser supports `navigator.bluetooth.getDevices()`.

Electron has no device chooser of its own. Its main process receives the
devices found and picks one:

```js
// Electron main process
win.webContents.on('select-bluetooth-device', (event, devices, callback) => {
  event.preventDefault();
  if (devices.length) callback(devices[0].deviceId);   // or show your own list
});
```

The renderer then uses the transport exactly as a browser does; the list
holds the devices that matched the service UUID filter.

## Quick start: simulator

`SimulatedRing` is a `Transport` that needs no hardware and no Bluetooth. It
runs in a browser, in Node.js and in tests.

```ts
import { RingSession } from '@synolabs/ringsdk';
import { SimulatedRing } from '@synolabs/ringsdk/sim';

const ring = new SimulatedRing({ qvar: true });
const session = new RingSession(ring);
session.on('imu', (batch) => console.log(batch.seq, batch.samples.length));
session.on('touch', (frame) => console.log(frame.active, frame.position));

await session.open();
await session.enableNotifications('touch');
await session.startImuStream('record', { orientation: true });

ring.touchAt(0.3);      // a finger on the strip, 30 % from the left
ring.touchAt(null);     // lifted
ring.dropLink();        // the link is lost; the session reconnects

await session.close();
```

The simulator speaks the same protocol version as the SDK and follows the
protocol's rules: acknowledgements, version and capability gating, the
orientation encoding, how touch counts become a contact and a position. Its
timing, link parameters and waveforms are stand-ins, not measurements.
`new SimulatedRing({ protoVersion: 100 })` behaves like a ring from before
protocol 0.1.1.

A runnable version is in [`examples/simulator.mjs`](examples/simulator.mjs):
`pnpm build && node examples/simulator.mjs`.

## Features

- **Discovery by service UUID.** `requestRing()` and
  `WebBluetoothTransport.request()` filter on the SynoRing service UUID
  (`SERVICE_UUID`) only; the advertised name is for display and is never used
  for matching. To insist on one ring, pass its serial number:
  `new RingSession(transport, { serial })` rejects with `RingIdentityChanged`
  when another ring answers. The serial is read from the device after
  connecting.
- **Protocol version check.** `PROTOCOL_VERSION` (`"0.1.1"`) is the protocol
  this release is built for. A ring reports its version as one number,
  `major * 10000 + minor * 100 + patch` (`session.info.protoVersion`, 101 for
  0.1.1; `session.info.protocol` is the same as text). This release accepts
  0.1.x, i.e. `MIN_PROTO_VERSION = 100` to `MAX_PROTO_VERSION = 199`. Anything
  else makes `open()` reject with `ProtocolMismatch`, whose message and
  `upgrade` property say which side is behind, for example "ring speaks
  protocol 0.2.0, this SDK supports 0.1.x: update the SDK" or "... 0.0.3 ...:
  update the firmware". `formatProtocolVersion(101)` gives `"0.1.1"`. What
  0.1.1 added (Qvar, touch recalibration, per-electrode touch tuning) is not
  available from a 0.1.0 ring; each entry below says what happens there.
- **IMU streaming.** `startImuStream(profile, config?)` with the profiles
  `'realtime'` (low latency, 2 samples per packet) and `'record'` (12 samples
  per packet); `config` overrides individual settings (`odrHz`, `accelFsG`,
  `gyroFsDps`, `batchSize`, `orientation`), which are checked against
  `session.info.capabilities` before anything is sent. Batches arrive through
  `session.on('imu', ...)`; `batch.seq` counts them, and `batch.streamBoundary`
  marks the first one after a start or a reconnect. Only one stream runs on a
  session: a second start rejects with `RingBusy`. `stopImuStream()` returns
  the ring to its idle link unless touch is still being watched.
- **Orientation.** With `{ orientation: true }` every sample carries the
  ring's fused quaternion. `Quaternion` offers `conjugate()`, `multiply()`,
  `rotate(vector)`, `normalized()`, `toEuler()` and `toArray()`. `Tare` stores
  a pose as the reference so that later ones are relative to it:
  `tare.zero(sample.orientation)` (with `true` as second argument only the
  heading is zeroed), `tare.apply(sample.orientation)`, `tare.clear()`.
  Zeroing happens in the SDK only: nothing is written to the ring. Requesting
  orientation from a ring that does not report the capability rejects with
  `Unsupported` before anything is sent. With orientation on, a packet holds
  at most 9 samples (10 at 960 Hz), and at 960 Hz the batch size must be even.
- **Qvar.** On a ring with a Qvar electrode (`session.info.capabilities.qvar`)
  every sample carries `sample.qvarMv`, the IMU's Qvar (electric charge
  variation) channel in millivolts: raw counts divided by the sensor's typical
  78 counts per mV, unfiltered. It needs no option and is filled at sample
  rates up to 240 Hz; at 480 and 960 Hz it is 0. On a ring without the
  electrode, and on any 0.1.0 ring, it is `null`.
- **Touch.** `enableNotifications('touch')` turns touch frames on, without
  any start command; `session.on('touch', ...)` receives them: `position`
  0..1 along the strip (`null` when nothing touches) and the six raw
  electrode counts in `sensors`.
- **Touch tuning.** `session.status.touchConfig` is the `TouchConfig` the ring
  runs with, and `setTouchConfig(config)` applies a new one and resolves with
  what the ring reads back. Besides the thresholds, release time and
  `sensitivity`, a config can carry `electrodeSensitivityOffset` and
  `electrodeGainPct`, six values each in the order of `TouchFrame.sensors`: an
  offset added to `sensitivity` for that electrode (the sum stays within 0..3)
  and a gain in percent (25..400) applied to its count before the thresholds
  and the position are evaluated. A list that is left out or empty keeps what
  the ring has. `recalibrateTouch()` makes the ring take a new idle baseline
  without changing any setting; keep the strip untouched until it resolves, a
  few seconds later. Both additions need a ring with protocol 0.1.1: on 0.1.0
  the per-electrode values reject with `Unsupported` before anything is sent,
  and `recalibrateTouch()` rejects with `RingCommandError`, status 2.
- **Clock sync.** Device timestamps are mapped onto the host clock with
  four-timestamp probes and drift tracking. A calibration runs in the
  background after every connection and again when it is older than 30 s;
  until the first one completes, times are estimated from notification
  arrival. `batch.calibrationId` tells which calibration a time was computed
  with (0: none yet), `session.syncClock()` runs one on demand,
  `session.clock.snapshot()` shows state and uncertainty, and the
  `'clockSync'` event reports each result. `{ clockSync: false }` turns the
  automatic calibration off.
- **Reconnect.** Lost links are re-established with exponential back-off
  (`ReconnectPolicy`; pass `reconnect: null` to disable), notifications and a
  running stream are restored, and the `'connection'` event reports the
  transitions. A reconnect only accepts the ring the session was opened with.
  Commands in flight when the link drops fail with `RingDisconnected`; they
  are never repeated.
- **Profiles and link.** `setProfile('idle' | 'realtime' | 'record')` or a
  `CustomProfile` resolves with the link parameters actually negotiated.
  `session.linkTimeoutMs()` is how long a command may take on the current
  link; every command waits at least that long.
- **Power.** `setPowerPolicy(...)`, and three commands that take the ring off
  the air and therefore require `{ confirm: true }`:
  `standby({ confirm: true })`, `ship({ confirm: true })` and
  `reboot({ confirm: true })`. `reboot` resolves once the same ring is
  connected again, with `'soft'` or `'hard'`.
- **Status.** `session.status` holds the latest `DeviceStatus` (battery,
  stream settings, profile, link, touch settings) and is kept current by the
  ring's notifications; `refreshStatus()` reads it again and the `'status'`
  event reports changes. `battery.percent` is `null` while the ring has no
  estimate.
- **Frame dump.** `synosdk-dump --accel-fs 4 --gyro-fs 2000` reads
  `<channel> <hex>` lines (`imu` or `touch`, one notification payload each) on
  stdin and prints one JSON object per sample or frame, for comparing decoders
  across languages. It needs no ring and no Bluetooth. The same tool is
  available as functions from `@synolabs/ringsdk/dump`. The reference vectors
  are in [`conformance/decode`](../conformance) at the repository root:

  ```
  node typescript/bin/synosdk-dump.mjs < conformance/decode/edge.txt | diff - conformance/decode/edge.expected.jsonl
  ```

  In a project that has the package installed, the tool is
  `npx --no-install synosdk-dump`.

### Firmware update

`@synolabs/ringsdk/firmware` installs a firmware release on a ring over the
link the session already has, and reads the release manifest that says which
firmware is current.

```ts
import { MAX_PROTO_VERSION, MIN_PROTO_VERSION } from '@synolabs/ringsdk';
import {
  LATEST_MANIFEST_URL, checkFirmwareDownload, firmwareOffer, parseFirmwareManifest, updateFirmware,
} from '@synolabs/ringsdk/firmware';

// 1. What is the latest release, and is it for this ring?
const manifest = parseFirmwareManifest(await download(LATEST_MANIFEST_URL));
const offer = firmwareOffer(manifest, session.info, [MIN_PROTO_VERSION, MAX_PROTO_VERSION]);

if (offer.state === 'available') {
  // 2. Fetch the image and check it against the manifest.
  const image = await download(offer.image.ota.url); // a Uint8Array
  checkFirmwareDownload(image, offer.image.ota);

  // 3. Install it. The ring restarts once; the session reconnects by itself.
  const result = await updateFirmware(session, image, {
    expectedHash: offer.image.ota.imageHash,
    onProgress: ({ stage, sentBytes, totalBytes }) => showProgress(stage, sentBytes / totalBytes),
  });
  console.log('now running', result.image.version, session.info.fwVersion);
}
```

- **The manifest** is `manifest.json` of a release of
  [SynoRing/ring-firmware](https://github.com/SynoRing/ring-firmware#releases);
  `LATEST_MANIFEST_URL` always answers with the one of the latest release.
  `firmwareOffer` returns `available`, `current`, `unsupported-ring` (no image
  for this model and hardware revision) or `unsupported-protocol` (the release
  speaks a protocol this SDK does not: update the application first).
  `compareFirmwareVersions` orders version texts as semantic versioning does,
  so a `0.2.0-dev` build is older than `0.2.0`.
- **Downloading is the application's part.** GitHub serves release files
  without CORS headers, so a web page cannot fetch them: in Electron, download
  in the main process and pass the bytes to the renderer; on the web, go
  through a server of your own. `download` above stands for that.
- **`updateFirmware`** uploads the image, has it started on trial, restarts
  the ring and waits until the ring is back and has confirmed the image.
  `onProgress` reports the stages `prepare`, `upload`, `verify`, `activate`,
  `reboot` and `confirm`. It resolves once the new image is running and
  confirmed, immediately with `alreadyCurrent: true` when the ring already
  runs that image, and continues an upload of the same file that was cut off.
  The session must reconnect by itself (its default).
- **Failures** reject with `FirmwareUpdateError`, whose `stage` says how far
  the update got. The ring is never left without firmware: until the restart
  it keeps what it had, and an image that does not start, or does not confirm
  itself, is replaced by the previous one at the following reset.
- **`readImageSlots(session)`** lists the ring's two image slots: the version
  and hash in each, which one runs, and whether it is confirmed.
- **One user of the update service at a time.** On one session, readings of
  the slots and an update take turns: an update waits for a reading that is
  under way, and `readImageSlots` rejects with `RingBusy` while an update is
  running. Code that talks to the service through `Transport.smp()` directly
  has to keep to the same rule, because the service is a single
  characteristic and its answers do not say whom they are for.
- **Over Web Bluetooth** the page may use the update service only for a ring
  chosen through `requestRing()` (or `WebBluetoothTransport.request()`) of
  this version of the SDK, because the chooser request has to name the
  service. A ring the user allowed through an earlier version must be chosen
  once more. Web Bluetooth does not tell the link's MTU, so the SDK measures
  how much one write may carry before it uploads.
- **Other transports** offer the update channel by implementing the optional
  `smp()` of `Transport`: writes without response to MCUmgr's SMP
  characteristic and its notifications, and `maxWriteLength` when the
  platform knows the MTU. `SimulatedRing` has it, with its image slots in
  `ring.firmware`.
- Keep the ring on its charger and in range during an update.

### Diagnostics (unstable)

`session.status.diagnostics` holds the supply monitor and the boot and power
diagnostics, and the `'log'` event carries the device log stream.
`@synolabs/ringsdk/diagnostics` has their types and two helpers,
`powerContractErrors()` and `powerRegister()`. These follow the firmware's
internals and may change in any release; apart from the `Diagnostics` type
nothing of that module is exported from the main entry point.

### Not in this package

The Python SDK in this repository also offers recording and replay, the
WebSocket Hub, touch gestures (tap, double tap, swipe), a bounded stream queue
with statistics, and scanning without a chooser. This package has none of
these yet.

## Protocol version rules

- The version is `major.minor.patch`; on the wire it is
  `major * 10000 + minor * 100 + patch`.
- Additive changes raise the patch number. An SDK built for 0.1.z works with
  every 0.1.x ring; fields and commands a ring does not know are gated as the
  feature list says.
- A ring outside 0.1.x is refused at `open()` with `ProtocolMismatch`. Below
  the range the firmware is behind (`upgrade: 'firmware'`), above it the SDK
  is (`upgrade: 'sdk'`).
- What a ring can do is read from `session.info.capabilities`, not inferred
  from version numbers or the firmware version text.

The wire format is specified in [`proto/PROTOCOL.md`](../proto/PROTOCOL.md).

## Errors

All errors derive from `RingError`: `RingNotFound`, `RingDisconnected`,
`RingTimeoutError` (its `stage` says whether the write or the reply was
missing), `RingCommandError` (the ring rejected a command; carries `status`
and `detail`), `RingBusy`, `RingIdentityChanged`, `ProtocolMismatch` and
`Unsupported`, and `FirmwareUpdateError` (its `stage` says where a firmware
update stopped). Arguments that fail validation before anything is sent are
reported with the standard `RangeError`.

## Development

```
cd typescript
pnpm install
pnpm gen              # regenerate src/gen from ../proto/synoring.proto
pnpm gen:check        # verify the checked-in bindings are current
pnpm typecheck
pnpm test             # no ring or Bluetooth adapter needed
pnpm build            # tsc -> dist/
```

Node.js 18 or newer; development uses pnpm.

### Releasing

Set `version` in `package.json` and `VERSION` in `src/index.ts`, commit, then
tag that commit `typescript-v<version>` and push the tag. The
`publish-typescript.yml` workflow checks that the tag names the version, runs
the checks above and publishes to npm through trusted publishing, so no npm
token is involved. A version with a suffix (`0.3.0-rc.1`) goes to the
dist-tag `next`.

The tests run against the simulated ring and a stand-in for the browser's
Bluetooth objects. They include the shared decode vectors in
[`conformance/decode`](../conformance), compared byte for byte, and
`test/fixtures/golden.json`: bytes and decoded values produced by the Python
SDK in this repository, which the TypeScript codec and clock must reproduce.
To regenerate that file after a change to the protocol or to the Python SDK's
decoding (needs Python with the `protobuf` package):

```
python scripts/gen-fixtures.py
```

`src` is compiled twice by `pnpm typecheck`: once with neither DOM nor Node.js
typings, which keeps the core portable, and once together with the tests.
