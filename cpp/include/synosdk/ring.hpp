// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "synosdk/transport.hpp"
#include "synosdk/types.hpp"

namespace synosdk {

namespace detail {
class Session;
struct StreamState;
}  // namespace detail

/// How `Ring::connect` picks and maintains its device.
struct ConnectOptions {
    /// Connect to this transport address. Empty = scan for rings.
    std::string address;
    /// Accept only the ring with this serial number. The serial is confirmed
    /// from the device's INFO characteristic after connecting; with an empty
    /// `address`, rings in range are tried until it matches.
    std::string serial;
    /// Budget for scanning and for establishing each connection.
    std::chrono::milliseconds timeout{15000};
    /// Transport to use. Empty = the built-in BLE backend of this platform.
    std::shared_ptr<Transport> transport;
    /// Automatic reconnection after an unexpected loss of the link.
    ReconnectPolicy reconnect;
    /// Calibrate the device clock on connection and refresh it every ~30 s.
    /// Turn this off for transports whose round-trip time is not the radio
    /// link's (replay, proxies).
    bool auto_clock_sync = true;
    /// Minimum time to wait for a command acknowledgement. The actual wait is
    /// longer on slow links (see `Ring::link_timeout`).
    std::chrono::milliseconds command_timeout{2000};
};

/// Parameters of `Ring::stream_imu`. An aggregate, so C++20 code can write
/// `ring.stream_imu({.profile = Profile::Realtime, .odr_hz = 240, .orientation = true})`.
struct StreamOptions {
    /// `Realtime`, `Record`, or `Custom` together with `custom`.
    Profile profile = Profile::Realtime;
    std::uint32_t odr_hz = 240;
    std::uint32_t accel_fs_g = 4;
    std::uint32_t gyro_fs_dps = 2000;
    /// Samples per notification. 0 = the profile's default: 12 for `Record`,
    /// `custom->batch_size` for `Custom`, otherwise 2.
    std::uint32_t batch_size = 0;
    /// Ask the ring for orientation. Throws `Unsupported` on a device without
    /// `Capabilities::orientation`.
    bool orientation = false;
    /// Link parameters for `Profile::Custom`.
    std::optional<CustomProfile> custom;
    /// Capacity of the `pop` queue, in batches.
    std::size_t queue_capacity = 64;
    /// When the stream ends, drop the IMU subscription and, unless touch is
    /// in use, return the ring to the IDLE profile. IDLE's slow link makes
    /// the next commands take seconds; set false when restarting streams often.
    bool idle_on_exit = true;
};

/// Explicit confirmation required by commands that turn the ring off or
/// restart it. Pass `synosdk::confirm_device_off`.
struct ConfirmDeviceOff {
    explicit constexpr ConfirmDeviceOff() = default;
};
inline constexpr ConfirmDeviceOff confirm_device_off{};

enum class RebootKind {
    Soft,  ///< MCU reset.
    Hard,  ///< Full power cycle through the PMIC.
};

/// Handle returned when registering a callback; pass it to `remove_callback`.
using CallbackId = std::uint64_t;

/// A running IMU stream. Movable, not copyable. Destroying it stops the
/// stream on the ring (errors are swallowed; call `stop` to see them).
///
/// Two ways to consume, usable together:
///
/// - `latest()` for control loops that want the newest sample and do not care
///   about the ones in between;
/// - `pop()` for recording: a bounded queue of batches in arrival order. When
///   the consumer falls behind, the oldest batch is discarded and counted in
///   `stats().queue_overflow`; nothing is dropped silently.
///
/// Every sample carries two timestamps: `t_dev_us` on the ring's own time
/// axis (use this one for signal processing) and `t_host` on the host wall
/// clock (use it to align with other host-side data).
class ImuStream {
public:
    ImuStream(ImuStream&& other) noexcept;
    ImuStream& operator=(ImuStream&& other) noexcept;
    ImuStream(const ImuStream&) = delete;
    ImuStream& operator=(const ImuStream&) = delete;
    ~ImuStream();

    /// The most recent sample, or nothing before the first one arrives.
    std::optional<ImuSample> latest() const;

    /// Take the oldest queued batch, waiting up to `timeout` for one. Returns
    /// false on timeout and after the stream was stopped and drained. Throws
    /// the terminal error (`Disconnected`, `IdentityChanged`, ...) once the
    /// queue is drained if the connection ended for good.
    bool pop(ImuBatch& out, std::chrono::milliseconds timeout = std::chrono::milliseconds{0});

    /// Call `callback` for every batch / sample, on an SDK thread. Callbacks
    /// must return quickly and must not make blocking SDK calls (those throw
    /// `Busy`); `latest`, `stats` and `zero` are fine. An exception escaping a
    /// callback is logged and dropped.
    void on_batch(std::function<void(const ImuBatch&)> callback);
    void on_sample(std::function<void(const ImuSample&)> callback);

    /// Loss, overflow, rate and latency since the stream started.
    StreamStats stats() const;

    /// The IMU configuration in force.
    ImuConfig config() const;

    /// SDK-side zeroing of orientation: the latest orientation becomes the
    /// reference, and every later sample reports its orientation relative to
    /// it. Nothing is sent to the ring. Returns false when no orientation
    /// sample has arrived yet (or orientation is not enabled).
    bool zero(ZeroMode mode = ZeroMode::Full);

    /// Undo `zero`: report orientation as the ring sends it.
    void clear_zero();

    /// True from a successful start until `stop` or the end of the connection.
    bool active() const;

    /// Stop the stream on the ring and release it. Idempotent. Throws if the
    /// stop command fails; the stream is released regardless.
    void stop();

private:
    friend class Ring;
    ImuStream(std::shared_ptr<detail::Session> session, std::shared_ptr<detail::StreamState> state);

    std::shared_ptr<detail::Session> session_;
    std::shared_ptr<detail::StreamState> state_;
};

/// One connected ring.
///
/// Calls block until the ring has answered and report failure by throwing a
/// subclass of `synosdk::Error`. Methods may be called from any thread.
/// Callbacks run on SDK threads, one at a time; they must return quickly and
/// must not make blocking calls on the same `Ring` (those throw `Busy`).
///
/// After an unexpected loss of the link the session reconnects by itself
/// (see `ReconnectPolicy`), verifies that it reached the same serial number,
/// and restores subscriptions and a running IMU stream. Commands in flight
/// when the link drops fail with `Disconnected` and are not retried.
class Ring {
public:
    /// Scan, connect and perform the handshake. Throws `NotFound`,
    /// `ProtocolMismatch`, `IdentityChanged`, `Timeout`, `Unsupported` (no BLE
    /// backend in this build and no transport given) or a transport error.
    static Ring connect(ConnectOptions options = {});

    /// Rings currently advertising. `transport` empty = built-in backend.
    static std::vector<Advertisement> scan(
        std::chrono::milliseconds timeout = std::chrono::milliseconds{5000},
        std::shared_ptr<Transport> transport = {});

    Ring(Ring&& other) noexcept;
    Ring& operator=(Ring&& other) noexcept;
    Ring(const Ring&) = delete;
    Ring& operator=(const Ring&) = delete;
    /// Closes the connection.
    ~Ring();

    /// Stop streaming, fail waiting calls and release the link. Idempotent.
    void close() noexcept;

    /// Whether the session is ready for commands right now.
    bool is_connected() const;

    /// Static identity and capabilities, cached from the last handshake.
    DeviceInfo info() const;

    /// Read the current status from the ring.
    DeviceStatus status();

    /// The most recent status without talking to the ring.
    DeviceStatus cached_status() const;

    /// Address, host-side RSSI and MTU as far as the transport knows them.
    LinkInfo link() const;

    // --- callbacks -------------------------------------------------------

    /// Touch frames. Needs no start command: registering the first callback
    /// enables the notification, removing the last one disables it.
    CallbackId on_touch(std::function<void(const TouchFrame&)> callback);
    /// Status notifications from the ring.
    CallbackId on_status(std::function<void(const DeviceStatus&)> callback);
    /// Connected / Disconnected / Reconnecting.
    CallbackId on_connection(std::function<void(const ConnectionEvent&)> callback);
    /// Log lines emitted by the firmware.
    CallbackId on_log(std::function<void(const LogMessage&)> callback);
    /// Unregister a callback. When this returns the callback is not running
    /// and will not be called again.
    void remove_callback(CallbackId id);

    // --- streaming -------------------------------------------------------

    /// Select the profile, apply the IMU configuration and start streaming.
    /// Only one stream may exist per connection (`Busy` otherwise).
    ImuStream stream_imu(StreamOptions options = {});

    // --- commands --------------------------------------------------------

    /// Validate against `info().capabilities` and apply all IMU settings.
    void set_imu_config(const ImuConfig& config);
    /// Change the stream profile and wait for the negotiated link parameters.
    LinkParams set_profile(Profile profile);
    LinkParams set_profile(const CustomProfile& custom);
    void start_stream();
    void stop_stream();
    /// Persist a new device name of 1..26 bytes of printable UTF-8.
    void set_name(const std::string& name);
    /// Apply touch tuning and return the values read back from the ring.
    /// The per-electrode lists need a ring with protocol 0.1.1 or later
    /// (`Unsupported` otherwise, with nothing sent); an empty list keeps what
    /// the ring has. The ring answers `CommandError` with `AckStatus::Range`
    /// when `sensitivity` plus an offset it kept leaves 0..3.
    TouchConfig set_touch_config(const TouchConfig& config);
    /// Re-acquire the touch baseline with the current settings and return
    /// them. The ring resets its touch controller; thresholds and gains are
    /// unchanged and nothing is stored. Keep the strip untouched until the
    /// call returns (a few seconds): whatever rests on it becomes the new
    /// zero. A ring older than protocol 0.1.1 answers `CommandError` with
    /// `AckStatus::Unsupported`.
    TouchConfig recalibrate_touch();
    /// Persist the automatic standby and wake policy.
    void set_power_policy(const PowerPolicy& policy);

    /// Seconds a command round trip may take on the current link, at least
    /// `minimum_s`. Peripheral latency makes an idle ring listen only every
    /// few connection events, which can take seconds.
    double link_timeout(double minimum_s = 0.0) const;

    // --- clock -----------------------------------------------------------

    /// Run an active calibration (eight round trips) now.
    ClockSync sync_clock();
    /// Current state of the device-to-host clock mapping.
    ClockState clock() const;

    // --- power -----------------------------------------------------------
    // These turn the ring off or restart it and need `confirm_device_off`.

    /// Enter standby (System OFF). The ring disconnects and only a touch or
    /// motion wakes it; there is no command to turn it back on.
    void standby(ConfirmDeviceOff);
    /// Enter ship mode. Only accepted while charging; once the charger is
    /// removed the ring is off until a charger is connected again.
    void ship(ConfirmDeviceOff);
    /// Restart the ring and wait until the same serial is connected again.
    /// A hard reboot that the ring cannot do falls back to a soft one; the
    /// kind actually performed is returned.
    RebootKind reboot(ConfirmDeviceOff, RebootKind kind = RebootKind::Soft,
                      std::chrono::milliseconds timeout = std::chrono::milliseconds{60000});

private:
    explicit Ring(std::shared_ptr<detail::Session> session);
    detail::Session& session() const;

    std::shared_ptr<detail::Session> session_;
};

}  // namespace synosdk
