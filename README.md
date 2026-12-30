# SynoRing SDK

SDKs for the SynoRing developer ring, a BLE smart ring that streams a 6-axis
IMU, on-device orientation and a capacitive touch strip.

[简体中文](README.zh-CN.md)

| | Path | Status |
| --- | --- | --- |
| Wire protocol | [`proto/`](proto/PROTOCOL.md) | 0.1.1 |
| Python (`synosdk`) | [`python/`](python/README.md) | Preview. macOS, Windows, Linux |
| C++17 (`synosdk`) | [`cpp/`](cpp/README.md) | Preview. Linux (BlueZ); other hosts through your own transport |
| TypeScript (`@synolabs/ringsdk`) | [`typescript/`](typescript/README.md) | Preview. Browsers and Electron (Web Bluetooth); other hosts through your own transport |
| Decode vectors | [`conformance/`](conformance/README.md) | Shared by every SDK |

The ring firmware is open as well:
[SynoRing/ring-firmware](https://github.com/SynoRing/ring-firmware).

> **Preview.** The SDKs pass their offline test suites and decode the shared
> vectors identically, but this revision has not yet been run against a ring,
> and the C++ Linux backend has not yet been compiled. The Python and C++
> READMEs list exactly what is and is not verified.

## Python

```
pip install synosdk
```

```python
import synosdk

with synosdk.Ring.connect() as ring:                 # first ring in range
    print(ring.info.serial, ring.status().battery)
    with ring.stream_imu(profile="realtime", orientation=True) as imu:
        imu.zero()                                    # current pose becomes the reference
        for sample in imu:
            print(sample.accel_g, sample.gyro_dps, sample.orientation)
```

There is an asyncio API with the same names (`from synosdk import aio`),
recording and replay, a WebSocket hub for sharing one ring between programs,
firmware update, and a `synosdk` command-line tool. See
[`python/README.md`](python/README.md) and [`examples/python`](examples/python).

## C++

```sh
cmake -S cpp -B cpp/build -G Ninja
cmake --build cpp/build
```

```cpp
#include <synosdk/synosdk.hpp>

int main() {
    synosdk::Ring ring = synosdk::Ring::connect();   // first ring in range

    synosdk::StreamOptions options;
    options.profile = synosdk::Profile::Realtime;
    options.orientation = ring.info().capabilities.orientation;
    synosdk::ImuStream imu = ring.stream_imu(options);

    if (auto sample = imu.latest()) {
        // sample->accel_g, sample->gyro_dps, sample->orientation
    }
}
```

A native C++17 library with no dependencies beyond the standard library
(libsystemd for the Linux BLE backend). See [`cpp/README.md`](cpp/README.md)
and [`examples/cpp`](examples/cpp).

## What the ring provides

- Accelerometer and gyroscope at 30 to 960 Hz, timestamped on the device
  clock and mapped to host time by the SDK.
- An orientation quaternion per sample from the IMU's on-chip fusion, up to
  480 Hz. There is no magnetometer: heading is relative and drifts.
- Qvar (electric charge variation) in millivolts with every sample up to
  240 Hz, on rings that have the electrode.
- Touch position and per-electrode values, with tuning of the thresholds and
  of each electrode's gain, and recalibration of the idle baseline.
- Stream profiles for low latency or loss-free recording.

Rings are found by their service UUID, never by name, and need no pairing.
Read [Security](proto/PROTOCOL.md#security) before using a developer ring
outside a lab: the link is not encrypted and firmware update is not
authenticated.

## Protocol

[`proto/synoring.proto`](proto/synoring.proto) is the source of truth for the
firmware and every SDK; [`proto/PROTOCOL.md`](proto/PROTOCOL.md) describes the
GATT layout, handshake, units, time base and compatibility rules. The SDKs
check the protocol version when they connect and say which side to update if
it does not match.

## Repository layout

```
proto/         protocol definition and specification
python/        Python package
cpp/           C++ library
typescript/    TypeScript package
examples/      example programs per language
conformance/   decode vectors every SDK must reproduce
```

## License

Apache-2.0, see [LICENSE](LICENSE). The C++ library bundles
[nanopb](https://github.com/nanopb/nanopb) (zlib license) in
`cpp/third_party/nanopb`.
