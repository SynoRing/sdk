# synosdk for C++

A C++17 SDK for the SynoRing smart ring: a BLE device with a 6-axis IMU and a
capacitive touch strip.

This is a native implementation of the ring's protocol (version 0.1.1), not a
binding to another SDK. It has no dependencies beyond the C++ standard
library and, for the Linux BLE backend, libsystemd. Nothing is downloaded at
configure time.

> **Status.** The protocol, session and clock layers are covered by unit tests
> that run against a scripted transport. Nothing in this directory has been run
> against a physical ring yet, and the Linux BLE backend has not been compiled.
> See [What is and is not verified](#what-is-and-is-not-verified).

## Build

Requirements: CMake 3.16 or later and a C++17 compiler. On Linux, the BLE
backend additionally needs the libsystemd development files and `pkg-config`
(`libsystemd-dev` on Debian and Ubuntu, `systemd-devel` on Fedora).

```sh
cmake -S cpp -B cpp/build -G Ninja
cmake --build cpp/build
ctest --test-dir cpp/build --output-on-failure
```

Options:

| Option | Default | Meaning |
| --- | --- | --- |
| `SYNOSDK_BLUEZ` | `ON` on Linux, forced `OFF` elsewhere | Build the BlueZ (D-Bus) BLE backend |
| `SYNOSDK_BUILD_TESTS` | `ON` when built on its own | Unit tests, run with `ctest` |
| `SYNOSDK_BUILD_TOOLS` | `ON` when built on its own | The `synosdk_dump` tool |
| `SYNOSDK_BUILD_EXAMPLES` | `OFF` | The programs in `examples/cpp` |
| `SYNOSDK_SANITIZE` | `OFF` | AddressSanitizer and UndefinedBehaviorSanitizer |
| `SYNOSDK_WERROR` | `OFF` | Treat warnings as errors |
| `SYNOSDK_INSTALL` | `ON` when built on its own | Install rules and the CMake package |
| `BUILD_SHARED_LIBS` | `OFF` | Standard CMake switch; the default is a static library |

Everything is compiled with `-Wall -Wextra -Wpedantic`.

### Using it from your project

As a subdirectory or with FetchContent (tests, tools and install rules are off
by default in this mode):

```cmake
add_subdirectory(third_party/synosdk/cpp)
# or:
# FetchContent_Declare(synosdk GIT_REPOSITORY <repository URL> GIT_TAG <tag> SOURCE_SUBDIR cpp)
# FetchContent_MakeAvailable(synosdk)

target_link_libraries(my_app PRIVATE synosdk::synosdk)
```

Or installed:

```sh
cmake --install cpp/build --prefix /some/prefix
```

```cmake
find_package(synosdk REQUIRED)   # with CMAKE_PREFIX_PATH=/some/prefix
target_link_libraries(my_app PRIVATE synosdk::synosdk)
```

## Quick start

```cpp
#include <chrono>
#include <cstdio>

#include <synosdk/synosdk.hpp>

int main() {
    synosdk::Ring ring = synosdk::Ring::connect();   // first ring in range
    std::printf("%s, firmware %s\n", ring.info().serial.c_str(), ring.info().fw_version.c_str());

    ring.on_touch([](const synosdk::TouchFrame& touch) {
        if (touch.position) std::printf("touch at %.2f\n", *touch.position);   // 0..1
    });

    synosdk::StreamOptions options;
    options.profile = synosdk::Profile::Realtime;
    options.odr_hz = 240;
    options.orientation = ring.info().capabilities.orientation;
    synosdk::ImuStream imu = ring.stream_imu(options);
    // C++20: ring.stream_imu({.profile = synosdk::Profile::Realtime, .odr_hz = 240, .orientation = true});

    // Control loop: the newest sample, whenever you want it.
    if (auto s = imu.latest()) {
        s->accel_g;       // g
        s->gyro_dps;      // degrees per second
        s->orientation;   // std::optional<Quaternion>
        s->qvar_mv;       // std::optional<double>, millivolts
        s->t_dev_us;      // device clock, microseconds
        s->t_host;        // host wall clock, Unix seconds
    }

    // Recording: every batch in order, from a bounded queue.
    synosdk::ImuBatch batch;
    while (imu.pop(batch, std::chrono::milliseconds(200))) {
        // batch.samples ...
    }
}   // the stream stops and the connection closes here
```

`examples/cpp/print_imu.cpp` is a complete program; build it with
`-DSYNOSDK_BUILD_EXAMPLES=ON`.

To pick a particular ring, set `ConnectOptions::serial` or
`ConnectOptions::address`. Rings are discovered by their service UUID and
confirmed by the serial number they report; the device name is never used for
selection.

## How it is organised

| Layer | Header | What it does |
| --- | --- | --- |
| Public API | `ring.hpp` | `Ring`, `ImuStream`, `ConnectOptions`, `StreamOptions` |
| Session | (internal) | Handshake and protocol-version check, command/acknowledgement matching by `req_id`, timeouts, stream profile/config/start/stop, reconnection with identity check |
| Clock | `clock.hpp` | `DeviceClock`: maps device microseconds to host time |
| Codec | `codec.hpp` | Protobuf payloads to and from plain structs in physical units |
| Transport | `transport.hpp` | Abstract `Transport` (scan, connect, read, write, subscribe, link info) |

Also: `types.hpp` (data structs), `errors.hpp`, `quaternion.hpp`,
`logging.hpp`, `diagnostics.hpp`, `version.hpp`, and the umbrella header
`synosdk.hpp`.

**Blocking calls and callbacks.** Calls on `Ring` block until the ring has
answered and may be made from any thread. Callbacks (`on_touch`, `on_status`,
`on_connection`, `on_log`, `ImuStream::on_batch`, `on_sample`) run on SDK
threads, one at a time; they must return quickly, and a blocking call made
from inside one throws `Busy`.

**Errors.** Every failure is an exception derived from `synosdk::Error`:
`NotFound`, `Disconnected`, `IdentityChanged`, `ProtocolMismatch`, `Timeout`,
`CommandError` (carries the ring's status code), `Busy`, `Unsupported`,
`InvalidArgument`, `DecodeError`, `TransportError`. `ProtocolMismatch` says
whether the firmware or the SDK needs updating.

**Protocol version.** This SDK is built for protocol 0.1.1
(`synosdk::protocol_version`) and works with every 0.1.x ring. A ring reports
its version in `DeviceInfo::proto_version` as one number,
`major * 10000 + minor * 100 + patch` (0.1.1 is 101); the accepted range is
`protocol_version_min`..`protocol_version_max`, 100..199, and
`format_protocol_version(101)` gives `"0.1.1"`. Anything else fails the
handshake with `ProtocolMismatch`, for example "the ring speaks protocol
0.2.0, this SDK supports 0.1.x: update the SDK". A ring below the range,
including older firmware that reports 2 or 3, needs a firmware update.

**Timestamps.** Every sample and touch frame has two: `t_dev_us`, on the
ring's own clock (use it for signal processing; it does not jitter with the
radio), and `t_host`, the same instant on the host's wall clock (use it to
align with other host data). The mapping is calibrated with round-trip probes
on connection and refreshed in the background; `Ring::clock()` reports its
quality.

**Streams.** `ImuStream` is an RAII handle: destroying it stops the stream.
`latest()` never blocks and never queues. `pop()` reads a bounded queue; when
the consumer falls behind, the oldest batch is discarded and counted in
`stats().queue_overflow`, so loss is never silent. `stats().drops` counts
batches lost before they reached the host.

**Orientation.** If the ring reports the capability, `orientation = true`
adds a unit quaternion to each sample. Without the capability the request
throws `Unsupported`. `ImuStream::zero()` makes the current pose the reference
(SDK-side; nothing is sent to the ring), and `Quaternion` has the usual
helpers (`rotate`, `euler`, `conjugate`, product).

**Qvar.** On a ring with a Qvar electrode (`Capabilities::qvar`) every sample
carries `qvar_mv`, the IMU's Qvar (electric charge variation) channel in
millivolts: raw counts divided by the sensor's typical 78 counts per mV,
unfiltered. It needs no option and is filled at sample rates up to 240 Hz; at
480 and 960 Hz it is 0. On a ring without the electrode, and on any 0.1.0
ring, it is empty.

**Touch tuning.** `Ring::status().touch_config` is the `TouchConfig` the ring
runs with; `Ring::set_touch_config` applies a new one and returns what the
ring reads back. Besides the thresholds, release time and `sensitivity`, a
config can carry `electrode_sensitivity_offset` and `electrode_gain_pct`, six
values each in the order of `TouchFrame::sensors`: an offset added to
`sensitivity` for that electrode (the sum stays within 0..3) and a gain in
percent (25..400) applied to its count before the thresholds and the position
are evaluated. An empty vector keeps what the ring has.
`Ring::recalibrate_touch()` makes the ring take a new idle baseline without
changing any setting; keep the strip untouched until it returns, a few
seconds later. Both need a ring with protocol 0.1.1: on 0.1.0 the
per-electrode values throw `Unsupported` before anything is sent, and
`recalibrate_touch()` throws `CommandError` with `AckStatus::Unsupported`.

**Reconnection.** After an unexpected loss of the link the session reconnects
with exponential backoff, checks that it reached the same serial number
(`IdentityChanged` otherwise), notices a reboot by the ring's boot identity,
and restores subscriptions and a running stream. The first batch after a
restore has `stream_boundary` set.

**Turning the ring off.** `standby`, `ship` and `reboot` take the tag
`synosdk::confirm_device_off`, so they cannot be called by accident:
`ring.standby(synosdk::confirm_device_off)`. A ring in standby only wakes on
touch or motion; one in ship mode only on a charger.

**Diagnostics.** The types in `synosdk::diagnostics` expose firmware
internals for debugging. They are unstable and may change in any release.

**Not included:** firmware update (OTA), multi-ring hubs, recording to disk,
touch gesture recognition.

### Your own transport

The SDK talks to the ring through `synosdk::Transport`. Implement it to use a
BLE stack that has no built-in backend (CoreBluetooth, WinRT, an embedded
stack, a simulator) and pass it in `ConnectOptions::transport`. The contract
is in `transport.hpp`; `tests/mock_transport.hpp` is a complete example.

### BLE on Linux

`src/bluez/` contains a backend for BlueZ over D-Bus, using sd-bus. It is the
default transport on Linux. **It has not been compiled against libsystemd and
has never been run**: it was written on a machine without either, against the
documented BlueZ D-Bus API (`Adapter1` discovery with a UUID filter, `Device1`
`Connect` and `ServicesResolved`, `GattCharacteristic1` `ReadValue`,
`WriteValue`, `StartNotify`, and `PropertiesChanged` for `Value`), and only
syntax-checked against hand-written declarations of the sd-bus functions it
uses. Expect to fix things when it first meets a real system.

On macOS and Windows there is no built-in backend: `Ring::connect()` without a
transport throws `Unsupported`.

## synosdk_dump

`synosdk_dump` decodes raw notification payloads into JSON lines. Its purpose
is to check SDK implementations against each other: the same input must give
byte-identical output in every language.

```sh
synosdk_dump --accel-fs 4 --gyro-fs 2000 < frames.txt
```

Input is one payload per line, `imu <hex>` or `touch <hex>`. Output:

```json
{"ch":"imu","seq":0,"i":1,"t_dev_us":1004167,"a":[-1.000034,0.000000,0.000000],"g":[0.000000,0.000000,7.000000],"q":null,"qvar_mv":0.500000}
{"ch":"touch","t_dev_us":1234900,"active":true,"position":0.470000,"sensors":[0,120,255,80,0,0]}
```

The rules behind the numbers:

- Sample `k` of a batch has `t_dev_us = batch.t_dev_us + round(k * period)`,
  where `period` is the batch's `sample_period_us` if it is non-zero and
  `1e6 / odr_hz` otherwise, computed in double precision and rounded half to
  even.
- Acceleration in g is `raw * s`, with `s` = 0.000061, 0.000122, 0.000244 or
  0.000488 for a full scale of 2, 4, 8 or 16 g. Angular rate in dps is
  `raw * s`, with `s` = 0.00875, 0.0175, 0.035 or 0.07 for 250, 500, 1000 or
  2000 dps.
- `q` is `[w,x,y,z]`. It is present only if the batch carries exactly six
  orientation bytes per sample: `x`, `y`, `z` as little-endian int16 divided
  by 32767, and `w = sqrt(max(0, 1 - x*x - y*y - z*z))`.
- `qvar_mv` is `raw / 78`. The tool prints it for every sample, as it has no
  capabilities to consult; the library reports it only for a ring with
  `Capabilities::qvar`.
- Touch `position` is `raw / 1000` when the frame is active and `raw >= 0`,
  otherwise `null`.
- Floats are printed with six decimals.

The reference vectors are in [`conformance/decode`](../conformance) at the
repository root and are shared with the other SDKs: `edge.txt` (hand-written
edge cases) and `generated.txt` (321 payloads produced by `make_generated.py`
with the official protobuf runtime and these rules, not this library).

## Protocol code

Payloads are protobuf messages defined in `proto/synoring.proto`. They are
encoded and decoded with [nanopb](https://github.com/nanopb/nanopb), which is
an implementation detail: it never appears in a public header, and its
symbols are renamed with a `synosdk_` prefix so that an application's own
nanopb cannot collide with it.

- `third_party/nanopb/` is the nanopb runtime, unmodified (zlib licence, see
  `LICENSE.txt` there): version `nanopb-1.0.0-dev`, as shipped in nRF Connect
  SDK v3.3.1.
- `src/generated/synoring.pb.{c,h}` is generated code, checked in. It was
  produced by the nanopb generator `nanopb-0.4.6`. Generator and runtime agree
  on `PB_PROTO_HEADER_VERSION` 40, which is the compatibility check nanopb
  itself enforces at compile time, but they are not the same release.

After changing the protocol, regenerate with a `protoc` that has the nanopb
plugin:

```sh
PROTOC=/path/to/nanopb/generator-bin/protoc cpp/scripts/gen_proto.sh
```

## What is and is not verified

The test suite has 85 test cases in five suites, plus two end-to-end tests of
`synosdk_dump`. The 77 that cover protocol 0.1.0 were verified on macOS (Apple
silicon, Apple clang) by `ctest`. All 85, with the parts added for protocol
0.1.1 (Qvar, touch recalibration, per-electrode touch tuning), were run on
Linux (x86-64) with GCC 13 and clang 18 by compiling the sources directly
with the warning flags of the CMake build and without the BlueZ backend; that
state has not been through CMake, `ctest` or macOS.

- **codec**: decoding of every message, unit conversion for every full
  scale, per-sample timestamps, orientation, Qvar, size limits, command
  encoding checked against fixed byte strings and an independent wire-format
  reader.
- **clock**: calibration from round-trip probes, drift, bursts, delayed
  packets, monotonic mapping.
- **queue**: FIFO order, overflow counting, `latest`, timeouts, close.
- **quaternion**: rotation, Euler angles, zeroing.
- **session**: handshake, protocol version check (every 0.1.x accepted,
  older and newer rings refused with the side to update), device selection, acknowledgement matching, command errors and timeouts, stream
  lifecycle, callbacks, reconnection (same ring, another ring, rebooted ring,
  attempts exhausted), clock calibration, standby, ship and reboot, touch
  tuning and recalibration against rings of both protocol versions, all
  against a scripted mock transport.
- **dump_edge**, **dump_generated**: the `synosdk_dump` executable reproduces
  the reference output of both shared vector sets in `conformance/decode`.

The 0.1.0 tests pass under AddressSanitizer with UndefinedBehaviorSanitizer,
and under ThreadSanitizer. The 0.1.1 state was run under AddressSanitizer with
UndefinedBehaviorSanitizer (GCC 13, Linux); ThreadSanitizer was not run on it.

Not verified:

- **Anything involving a real ring.** No test here has exchanged a byte with
  hardware. Timing behaviour on a real radio link (latency, clock calibration
  quality, behaviour at high data rates) is untested.
- **The BlueZ backend**, as described above: not compiled, not run.
- **The CMake build anywhere but macOS with Apple clang.** GCC and clang on
  Linux have compiled the library, the tests and the tool only as described
  above. MSVC has not been tried.

### Running the sanitizers

```sh
cmake -S cpp -B cpp/build-asan -G Ninja -DSYNOSDK_SANITIZE=ON -DCMAKE_BUILD_TYPE=Debug
cmake --build cpp/build-asan
ctest --test-dir cpp/build-asan --output-on-failure
```

On macOS 26 with the Command Line Tools compiler (Apple clang 17), every
AddressSanitizer-instrumented program hangs before `main`, in the sanitizer
runtime; this is not specific to this project. Xcode's compiler (Apple clang
21) works. To use it without changing the system default, set
`DEVELOPER_DIR=/Applications/Xcode.app/Contents/Developer` in the environment
of the commands above and configure with
`-DCMAKE_C_COMPILER="$(xcrun --find clang)" -DCMAKE_CXX_COMPILER="$(xcrun --find clang++)"`.

## Layout

```
cpp/
  CMakeLists.txt
  cmake/                 package config template
  include/synosdk/       public headers
  src/                   implementation
    bluez/               Linux BLE backend (BlueZ over D-Bus)
    generated/           nanopb output for proto/synoring.proto
  third_party/nanopb/    nanopb runtime
  tools/                 synosdk_dump
  tests/                 unit tests, mock transport, reference vectors
  scripts/gen_proto.sh   regenerates src/generated
examples/cpp/            example programs
```

## Licence

Apache-2.0, see `LICENSE` at the repository root. The bundled nanopb runtime
is under the zlib licence (`third_party/nanopb/LICENSE.txt`).
