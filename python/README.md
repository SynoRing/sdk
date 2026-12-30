# synosdk (Python)

Python SDK for the SynoRing smart ring: accelerometer, gyroscope, on-device
orientation and the capacitive touch strip, over Bluetooth Low Energy.

It is built for protocol version 0.1.1 and works with every ring that speaks
protocol 0.1.x, which is what the public firmware does.

## Install

```
pip install synosdk              # BLE streaming, recording, replay, CLI
pip install "synosdk[hub]"       # + WebSocket Hub server and client
pip install "synosdk[ota]"       # + firmware update
pip install "synosdk[numpy]"     # + NumPy array helpers
```

From a checkout of this repository: `pip install -e "python[dev]"`.

Python 3.10 or newer. BLE goes through [bleak](https://github.com/hbldh/bleak),
so macOS, Windows and Linux (BlueZ) are the supported hosts.

## Quick start

```python
import synosdk

with synosdk.Ring.connect() as ring:                 # first ring in range
    print(ring.info.serial, ring.status().battery)
    with ring.stream_imu(profile="realtime", orientation=True) as imu:
        imu.zero()                                    # current pose becomes the reference
        for sample in imu:                            # blocks; ends when the stream closes
            print(sample.accel_g, sample.gyro_dps, sample.orientation)
```

`sample.accel_g` is in g, `sample.gyro_dps` in degrees per second,
`sample.orientation` a `Quaternion(w, x, y, z)` or `None`, `sample.qvar_mv`
the Qvar reading in millivolts or `None`. `sample.t_host` is the sample time
on the host clock (`time.time()` scale), `sample.t_dev_us` the device time in
microseconds.

More in [`examples/python`](../examples/python): `print_imu.py`,
`dual_rings.py` (two rings at once) and `air_mouse.py` (gyro pointer, Windows).

## Two APIs, one implementation

| | blocking | asyncio |
|---|---|---|
| import | `import synosdk` | `from synosdk import aio` |
| connect | `with synosdk.Ring.connect() as ring:` | `async with aio.Ring.connect() as ring:` |
| command | `ring.status(timeout=10)` | `await ring.status()` |
| stream | `with ring.stream_imu() as imu: for s in imu:` | `async with ring.stream_imu() as imu: async for s in imu:` |
| scan | `synosdk.scan()` | `await aio.scan()` |

The blocking API runs the asyncio implementation on one background thread;
names and arguments are the same on both sides. Blocking calls take a
`timeout` in seconds and raise `RingTimeoutError` when it expires. Callbacks
(`on_touch`, `imu.on_sample`, `imu.on_batch`) run on that background thread:
keep them short, and do not call blocking SDK methods from inside them.

## Features

- **Discovery by service UUID.** `scan()` and `connect()` match the SynoRing
  service UUID only; the advertised name is for display and is never used for
  matching. Pick a specific ring with `Ring.connect(address=...)` or
  `Ring.connect(serial=...)`; the serial is confirmed from the device after
  connecting.
- **Protocol version check.** `synosdk.PROTOCOL_VERSION` (`"0.1.1"`) is the
  protocol this release is built for. A ring reports its version as one
  number, `major * 10000 + minor * 100 + patch` (`ring.info.proto_version`,
  101 for 0.1.1; `ring.info.protocol` is the same as text). This release
  accepts 0.1.x, i.e. `MIN_PROTO_VERSION = 100` to `MAX_PROTO_VERSION = 199`.
  Anything else raises `ProtocolMismatch`, whose message and `upgrade`
  attribute say which side is behind, for example "ring speaks protocol
  0.2.0, this SDK supports 0.1.x: update the SDK" or "... 0.0.3 ...: update
  the firmware". `format_protocol_version(101)` gives `"0.1.1"`. What 0.1.1
  added (Qvar, touch recalibration, per-electrode touch tuning) is not
  available from a 0.1.0 ring; each entry below says what happens there.
- **IMU streaming.** Profiles `"realtime"` (low latency) and `"record"` (larger
  batches), or an explicit `ImuConfig(odr_hz=..., accel_fs_g=..., gyro_fs_dps=...,
  batch_size=...)`. Iterate samples (`for s in imu`) or batches
  (`imu.batches()`), or read the newest value without waiting with
  `imu.latest()`.
- **No silent loss.** The stream queue is bounded (`maxsize=64` batches).
  `on_overflow="drop_oldest"` keeps the newest data and counts every discarded
  batch in `imu.stats().queue_overflow`; `on_overflow="block"` applies
  back-pressure instead; `maxsize=0` keeps no queue for `latest()`-only loops.
  Batches lost over the air show up in `imu.stats().drops`.
- **Orientation.** With `orientation=True` every sample carries the ring's
  fused quaternion. `Quaternion` offers `conjugate()`, `multiply()` (also `*`),
  `rotate(vector)`, `normalized()` and `to_euler()`. `imu.zero()` stores the
  current pose as the reference so later samples are relative to it
  (`heading_only=True` zeroes yaw only); `imu.clear_zero()` undoes it. Zeroing
  happens in the SDK only: nothing is written to the ring, and recordings keep
  the untouched values. Requesting orientation from a ring that does not
  report the capability raises `Unsupported`.
- **Qvar.** On a ring with a Qvar electrode (`ring.info.capabilities.qvar`)
  every sample carries `sample.qvar_mv`, the IMU's Qvar (electric charge
  variation) channel in millivolts: raw counts divided by the sensor's typical
  78 counts per mV, unfiltered. It needs no option and is filled at sample
  rates up to 240 Hz; at 480 and 960 Hz it is 0. On a ring without the
  electrode, and on any 0.1.0 ring, it is `None`.
- **Touch.** `ring.touch()` iterates touch frames (position 0..1 and raw
  electrode counts), `ring.on_touch(callback)` delivers them to a callback, and
  `ring.touch_events()` yields `tap`, `double_tap` and `swipe` gestures.
- **Touch tuning.** `ring.status().touch_config` is the `TouchConfig` the ring
  runs with and `ring.set_touch_config(config)` applies a new one and returns
  what the ring reads back. Besides the thresholds, release time and
  `sensitivity`, a config can carry `electrode_sensitivity_offset` and
  `electrode_gain_pct`, six values each in the order of `TouchFrame.sensors`:
  an offset added to `sensitivity` for that electrode (the sum stays within
  0..3) and a gain in percent (25..400) applied to its count before the
  thresholds and the position are evaluated. An empty tuple keeps what the
  ring has. `ring.recalibrate_touch()` makes the ring take a new idle baseline
  without changing any setting; keep the strip untouched until it returns, a
  few seconds later. Both additions need a ring with protocol 0.1.1: on 0.1.0
  the per-electrode values raise `Unsupported` before anything is sent, and
  `recalibrate_touch()` raises `RingCommandError` with status 2.
- **Clock sync.** Device timestamps are mapped onto the host clock with
  four-timestamp probes and drift tracking; `ring.sync_clock()` runs a
  calibration on demand and `ring.clock.snapshot()` shows its state.
- **Reconnect.** Lost links are re-established with exponential back-off
  (`ReconnectPolicy`; pass `reconnect=None` to disable) and the stream is
  restored; `ring.connection_events()` reports the transitions.
- **Recording and replay.** `with ring.record("session.jsonl"):` writes decoded
  rows as JSON lines; `ring.record("session.bin", "bin")` writes the raw
  frames in a length-prefixed protobuf container. `ReplayTransport(path)` plays
  either format back through the same `Ring` API, and
  `synosdk.recording.reader.read_frames(path)` reads one without a `Ring`.
  Both formats keep Qvar; recordings made without it read back with
  `qvar_mv = None`.
- **Hub** (`hub` extra). `synosdk hub` serves one ring to several local
  consumers over WebSocket; `HubTransport("ws://127.0.0.1:8765")` is the client
  side and plugs into `Ring.connect(transport=...)`.
- **Firmware update** (`ota` extra). `ring.ota.images()` lists the MCUboot
  slots; `ring.ota.upgrade(path, progress=...)` uploads, tests and confirms an
  image.
- **Power.** `ring.power.set_policy(...)`, and three commands that take the
  ring off the air and therefore require `confirm=True`:
  `ring.power.standby(confirm=True)`, `ring.power.ship(confirm=True)` and
  `ring.power.reboot(confirm=True)`.
- **NumPy** (`numpy` extra). `synosdk.arrays.load_imu(path)` and
  `imu_arrays(samples)` return time, acceleration, rotation-rate,
  orientation and Qvar arrays.
- **Command line.** `synosdk scan | info | listen | record | replay | ota | hub
  | battery | dump`; select a ring with `--address` or `--serial`.
  `synosdk --version` and `synosdk info` show protocol versions in dotted
  form.
- **Frame dump.** `synosdk dump --accel-fs 4 --gyro-fs 2000` reads
  `<channel> <hex>` lines (`imu` or `touch`, one notification payload each) on
  stdin and prints one JSON object per sample or frame, for comparing
  decoders across languages. It needs no ring and no Bluetooth. Without the
  console script, `python -m synosdk.tools.dump` is the same tool. The
  reference vectors are in [`conformance/decode`](../conformance) at the
  repository root:

  ```
  synosdk dump < conformance/decode/edge.txt | diff - conformance/decode/edge.expected.jsonl
  ```

### Diagnostics (unstable)

`synosdk.diagnostics` holds the supply monitor, boot and power diagnostics
(`ring.status().diagnostics`) and the device log stream
(`synosdk.diagnostics.logs(ring)`). These follow the firmware's internals and
may change in any release; nothing in that module is exported from the top
level.

## Errors

All errors derive from `synosdk.RingError`: `RingNotFound`, `RingDisconnected`,
`RingTimeoutError`, `RingCommandError` (the ring rejected a command; carries
`status` and `detail`), `RingBusy`, `RingIdentityChanged`, `ProtocolMismatch`,
`Unsupported` and `OtaError`.

## Development

```
cd python
python -m pytest                    # no ring or Bluetooth adapter needed
python scripts/gen_proto.py         # regenerate src/synosdk/_proto from ../proto
python scripts/gen_proto.py --check # verify the checked-in code is current
```

The test suite runs against a fake transport. Tests that need `websockets` or
`smpclient` are skipped when the package is not installed. Async tests run
through a small hook in `tests/conftest.py`; `pytest-asyncio` is not needed.

## What is not verified

This release was migrated from an SDK that had been tested against hardware,
but this package itself has so far been checked offline only. Specifically:

- **No test has been run against a real ring.** Scanning, connecting,
  streaming, reconnect, clock sync and the power commands are exercised only
  through fake transports and a fake BLE adapter.
- **Orientation end to end.** Decoding and zeroing are unit-tested against the
  wire format; the output of a real ring has not been compared with a
  reference.
- **Qvar and touch tuning.** Qvar decoding, touch recalibration and
  per-electrode tuning are tested against the wire format and a fake ring
  only. The NumPy test, which covers the Qvar array, was skipped in the
  environment they were added in.
- **Hub.** Its end-to-end test needs `websockets` and was skipped in the
  environment this release was prepared in.
- **Firmware update.** Only the import path and the error paths were checked,
  and only with `smpclient` 7.0.1, which is older than the declared minimum
  (7.3). No image has been uploaded with this package.
- **The blocking API on Windows.** It drives BLE from a background thread,
  which is known to need care with WinRT threading models; this is untested.
  Linux (BlueZ) is untested as well. macOS was used for the offline checks.
- **Python versions.** Tests ran on 3.12 and an import check on 3.11; 3.10 and
  3.13 were not run.
- **Packaging.** `pip install` of a built wheel and the `synosdk` console
  script entry point were not exercised.
- `examples/python/air_mouse.py` moves the pointer through Win32 `SendInput`;
  only its mapping logic is tested.
