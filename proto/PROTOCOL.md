# SynoRing wire protocol

Protocol version **0.1.1**. This document and `synoring.proto` are the contract
between the ring firmware ([SynoRing/ring-firmware](https://github.com/SynoRing/ring-firmware))
and every SDK in this repository. `synoring.options` carries the size limits
the firmware (nanopb) enforces.

Everything on the wire is a protobuf message from `synoring.proto`, carried
whole in one GATT value. There is no framing, fragmentation or checksum layer
on top of GATT.

## Discovery

A ring is found by its **service UUID**, never by its name.

| Packet | Contents |
| --- | --- |
| Advertising | Flags, complete list of 128-bit service UUIDs (`f3a10000-5b2e-4c7d-9a6f-1e8c2d4b7a90`) |
| Scan response | Complete local name, up to 26 bytes (default `SynoRing_XXXX`, the last 4 hex digits of the serial) |

The name is user-settable (`SetDeviceName`) and is for display only. To pick
one ring out of several, use its BLE address or connect and compare
`DeviceInfo.serial`.

The ring accepts one connection at a time and stops advertising while
connected.

## GATT layout

Service `f3a10000-5b2e-4c7d-9a6f-1e8c2d4b7a90`. Characteristics share the base
and differ in the 16-bit field:

| Channel | UUID field | Properties | Message |
| --- | --- | --- | --- |
| IMU | `f3a10001` | notify | `ImuBatch` |
| Status | `f3a10002` | read, notify | `DeviceStatus` |
| Command | `f3a10003` | write (with response) | `Command` |
| Event | `f3a10004` | notify | `Event` |
| Touch | `f3a10005` | notify | `TouchFrame` |
| Info | `f3a10006` | read | `DeviceInfo` |

The ring also exposes the standard Device Information Service and the MCUmgr
SMP service (firmware update).

Link facts a host can rely on:

- ATT MTU up to 247, so a notification carries at most 244 bytes. The host
  should request the MTU exchange; the ring sizes every notification to the
  negotiated MTU.
- No pairing, bonding or encryption is required on any characteristic. See
  [Security](#security).
- A `DeviceStatus` read may be longer than one ATT payload; read it with a
  long read (read blob). Status notifications are shortened to fit the MTU by
  dropping the diagnostic part first.

## Handshake

1. Scan for the service UUID and connect.
2. Read **Info**. Check `proto_version` (see [Versioning](#versioning)): an
   SDK accepts the versions compatible with the one it was built for
   (currently 0.1.x, 100..199 on the wire) and must refuse anything else,
   telling the user which side to upgrade.
3. Read **Status** for `boot_id`, the current stream profile and link
   parameters.
4. Subscribe to **Event** and **Status**.
5. Synchronize clocks (see [Time](#time)).
6. When data is wanted: subscribe to **IMU** and/or **Touch**, then send
   `SetStreamProfile`, `SetImuConfig` and `StartStream`, in that order.

`DeviceInfo.boot_id` is a random non-zero value chosen at every boot. After a
reconnect, a changed `boot_id` means the ring restarted: device timestamps
start over and stream configuration is back to defaults. A changed `serial`
means it is a different ring.

## Commands and acknowledgements

A host writes one `Command` per GATT write. `req_id` is chosen by the host and
should be non-zero (zero marks events the ring sends on its own); the ring
answers on the **Event** channel:

- `Ack{req_id, status, detail}` for every command.
- `SetStreamProfile` additionally produces `ProfileApplied{req_id, ...}` with
  the link parameters that were actually obtained, shortly after the `Ack`.
- `GetDeviceTime` produces `TimeReply{req_id, ...}`, followed by its `Ack`.

| `AckStatus` | Meaning |
| --- | --- |
| `ACK_OK` | Done |
| `ACK_ERR_INVALID` | Malformed or unknown command |
| `ACK_ERR_UNSUPPORTED` | This hardware or firmware cannot do it |
| `ACK_ERR_BUSY` | Try again later (for example a profile change is still in flight) |
| `ACK_ERR_RANGE` | A parameter is outside what `Capabilities` lists |

Command timeouts must scale with the link: a reply can take several connection
intervals, and the interval can be hundreds of milliseconds while idle.

What a ring can do is read from `DeviceInfo.caps`, never inferred from the
firmware version string: sample rates, full-scale ranges, batch sizes,
profiles, OTA, orientation, Qvar.

## Streaming

`SetStreamProfile` selects how data is delivered:

| Profile | Intent | Link |
| --- | --- | --- |
| `PROFILE_IDLE` | No IMU stream | Slow connection interval, lowest power |
| `PROFILE_REALTIME` | Lowest latency; packets may be dropped when the link cannot keep up | 7.5–15 ms interval, small batches |
| `PROFILE_RECORD` | No sample loss while the link keeps up; packets are queued and retried | 30–50 ms interval, full packets |
| `PROFILE_TRANSFER` | Reserved for firmware update; IMU stream paused | Fast interval |
| `PROFILE_CUSTOM` | Caller-chosen batch size, interval, latency, PHY and motion gate | As requested |

`SetImuConfig` selects the sample rate (30, 60, 120, 240, 480 or 960 Hz), the
accelerometer and gyroscope full scale, the batch size (samples per FIFO
batch, 1..12) and whether orientation is included.

At 480 Hz and above, use a batch size that keeps the packet rate reasonable
(8 or more): one packet per two samples at 960 Hz is 480 packets per second,
more than most hosts will accept.

### `ImuBatch`

One notification holds consecutive samples.

- `samples[i]` holds raw 16-bit sensor counts. Convert with the full scale
  from `DeviceStatus` (as applied by the last `SetImuConfig`):

  | Accel full scale | g per count | | Gyro full scale | dps per count |
  | --- | --- | --- | --- | --- |
  | 2 g | 0.000061 | | 250 dps | 0.00875 |
  | 4 g | 0.000122 | | 500 dps | 0.0175 |
  | 8 g | 0.000244 | | 1000 dps | 0.035 |
  | 16 g | 0.000488 | | 2000 dps | 0.07 |

- `t_dev_us` is the device time of `samples[0]`. Sample `i` was taken at
  `t_dev_us + round(i * period)`, where `period` is `sample_period_us` if it
  is non-zero and `1e6 / odr_hz` otherwise. The product is computed in double
  precision and rounded half to even, so that every SDK produces the same
  integer. A batch with neither value is invalid.
- `seq` increments by one per notification and restarts at zero at a stream
  boundary. A gap in `seq` is a dropped packet.
- `stream_boundary` is set on the first packet after the stream (re)started
  or its configuration changed; timing is not continuous across it.
- `boot_id` matches `DeviceInfo.boot_id`.

### Orientation

When `SetImuConfig.orientation` is set (requires `Capabilities.orientation`),
`ImuBatch.orientation` holds 6 bytes per entry of `samples`, in the same
order: `x`, `y`, `z` of a unit quaternion as little-endian `int16`, scale
1/32767. The scalar part is `w = sqrt(max(0, 1 - x² - y² - z²))`, never
negative. With orientation off the field is empty. A receiver treats any other
length (not 6 bytes per sample) as "no orientation" for the whole batch.

- The quaternion comes from the IMU's on-chip 6-axis fusion (accelerometer +
  gyroscope). It rotates the sensor frame into a reference frame whose Z axis
  is aligned with gravity. There is no magnetometer: the heading is arbitrary
  at start-up and drifts slowly, so treat yaw as relative.
- The fusion output rate equals `odr_hz` up to `Capabilities.orientation_max_hz`
  (480). At 960 Hz it updates at 480 Hz and each value is repeated for two
  samples; the batch size must then be even.
- With orientation on, the ring groups at most 9 samples per FIFO batch (10
  at 960 Hz) whatever batch size was requested.
- A value may lag its sample by up to one sample period.
- Until the fusion block has produced its first value after the stream starts,
  entries are the identity quaternion (`0, 0, 0`).

### Qvar

Protocol 0.1.1 and later. On a ring with a Qvar electrode
(`Capabilities.qvar`), `ImuSample.qvar` holds the output of the IMU's Qvar
(electric charge variation) channel for the same FIFO time slot as the motion
data of that sample. No command enables it: it comes with the IMU stream.

- The value is a raw count. In millivolts it is `raw / 78` (78 counts per mV
  is the sensor's typical gain); it is not filtered.
- The Qvar channel runs at 240 Hz. The field is filled at sample rates up to
  240 Hz and is 0 at 480 and 960 Hz.
- Without `Capabilities.qvar` the field carries no data and must be ignored.

### `TouchFrame`

`position` is 0..1000 along the strip (divide by 1000), or -1 with
`active = false` when nothing is touching. `sensors` are the per-electrode
difference counts in physical left-to-right order; their number is
`DeviceInfo.touch.electrodes`.

### Touch tuning

`DeviceStatus.touch_config` reports the settings the touch controller runs
with, and `Command.set_touch_config` replaces them: the thresholds for
entering and holding a touch, the noise floor, the release time and
`sensitivity`, the controller's gain setting (0..3, 3 is the lowest gain).
The `Ack` arrives once the controller runs with the new values, not when the
command is received; `ACK_ERR_BUSY` means an earlier touch command is still
being applied.

Protocol 0.1.1 adds two per-electrode lists to `TouchConfig`, six entries
each in the order of `TouchFrame.sensors`:

| Field | Range | Meaning |
| --- | --- | --- |
| `electrode_sensitivity_offset` | `sensitivity + offset` within 0..3 | Added to `sensitivity` to give that electrode's gain setting in the controller |
| `electrode_gain_pct` | 25..400, 100 = unchanged | The ring scales that electrode's difference count by it before the thresholds, the noise floor and the position are evaluated. `TouchFrame.sensors` stay unscaled |

- `DeviceStatus.touch_config` always carries both lists.
- In `set_touch_config` an empty list keeps the ring's current values, so a
  host that only knows the five scalar fields does not disturb a
  per-electrode calibration. A list of one to five entries, or a value out of
  range, is answered with `ACK_ERR_RANGE`; that includes a new `sensitivity`
  that pushes a kept offset out of 0..3. More than six entries exceed the
  limit in `synoring.options`: such a command cannot be decoded and gets no
  `Ack`.
- A ring older than 0.1.1 ignores both lists and still answers `ACK_OK`, and
  its status carries neither. A host checks `proto_version` before it relies
  on them.
- Changing `sensitivity` or an electrode's effective setting recalibrates the
  controller, as `RecalibrateTouch` does.

`Command.recalibrate_touch` (`RecalibrateTouch`, protocol 0.1.1 and later)
resets the touch controller so that it takes a new baseline for every
electrode with the current settings. Nothing may touch the strip from the
command until its `Ack`, a few seconds later: whatever rests on the strip
becomes the new zero. The settings themselves do not change.

## Time

All device timestamps (`t_dev_us`) are microseconds on one monotonic device
clock that starts near zero at boot. They are comparable only within one
`boot_id`.

To map device time to host time an SDK uses both of:

- **Passive**: every notification gives a pair (device timestamp, host arrival
  time). Arrival is always late, never early, so the lower envelope of
  `arrival - t_dev` estimates the offset.
- **Active**: `GetDeviceTime` returns `TimeReply{t_dev_us, t_dev_tx_us}`: the
  device time when the command arrived (T2) and just before the reply was
  queued (T3). With the host send and receive times (T1, T4) this is a
  four-timestamp exchange; take several round trips and keep the one with the
  shortest round-trip time.

## Stability tiers

| Tier | Messages | Promise |
| --- | --- | --- |
| Stable | `DeviceInfo`, `DeviceStatus` (regular fields), `ImuBatch`, `TouchFrame`, all commands, `Event` | Changes follow the compatibility rules below |
| Diagnostic | `PowerDiagnostics`, `BootDiagnostics`, `PowerCheckpoint`, `SupplyMonitor`, `LogMessage` | No compatibility promise |

### Versioning

The protocol version is `major.minor.patch`. `DeviceInfo.proto_version`
carries it as one number, `major * 10000 + minor * 100 + patch`: 0.1.1 is
`101`, 0.1.2 would be `102`, 1.0.0 would be `10000`.

- Additive changes (new fields, commands, enum values) raise the patch
  number. Field numbers are never reused.
- Incompatible changes raise the minor number while the major number is 0,
  and the major number from 1.0.0 on.
- An SDK built for 0.1.z works with every 0.1.x ring (100..199). A lower
  number means the firmware is too old, a higher one that the SDK is.
- `synoring.proto` marks what a patch release added ("0.1.1+"). A ring that
  reports an earlier version does not send those fields and does not know
  those commands.
- What a ring can actually do is still read from `DeviceInfo.caps`, not
  inferred from the version.

Compatibility rules:

- Receivers ignore unknown fields and surface unknown enum values as their
  integer.
- A command the ring does not know is answered with `ACK_ERR_UNSUPPORTED`.

## Security

The developer firmware is deliberately open, and anyone publishing or using
it should know what that means:

- The link is not paired or encrypted. Any BLE host in range can connect to a
  ring that is not currently connected, read its data and send commands,
  including standby and reboot.
- Firmware update over BLE (MCUmgr SMP) is not authenticated, and images are
  signed with MCUboot's public development key. Anyone in range can install
  firmware on an idle ring.
- Because the ring accepts a single connection, a ring that is connected to
  its own host cannot be reached by a second one.

Do not use the developer firmware where that is not acceptable.

## Conformance

[`conformance/`](../conformance/README.md) holds payloads and the values every
SDK must decode from them, byte for byte.
