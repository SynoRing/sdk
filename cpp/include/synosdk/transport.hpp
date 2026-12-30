// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "synosdk/types.hpp"

namespace synosdk {

/// GATT service every SynoRing advertises. Rings are discovered by this UUID
/// only, never by name.
inline constexpr const char* service_uuid = "f3a10000-5b2e-4c7d-9a6f-1e8c2d4b7a90";

/// The characteristics of the SynoRing service. The numeric value is the last
/// byte of the first UUID group (`f3a100NN-...`).
enum class Channel : std::uint8_t {
    Imu = 1,      ///< Notify: `ImuBatch`.
    Status = 2,   ///< Read / notify: `DeviceStatus`.
    Command = 3,  ///< Write with response: `Command`.
    Event = 4,    ///< Notify: `Event` (acknowledgements, replies, logs).
    Touch = 5,    ///< Notify: `TouchFrame`.
    Info = 6,     ///< Read: `DeviceInfo`.
};

/// "imu", "status", "command", "event", "touch" or "info".
const char* to_string(Channel channel) noexcept;

/// Lowercase 128-bit UUID of a channel's characteristic.
std::string characteristic_uuid(Channel channel);

/// What a transport knows about its current link.
struct LinkInfo {
    bool connected = false;
    std::string address;
    std::optional<int> rssi_dbm;    ///< Latest host-side observation, if any.
    std::optional<unsigned> mtu;    ///< Negotiated ATT MTU, if the backend reports it.
};

/// A replaceable packet transport: BLE backends, simulators, replay sources.
///
/// Implement this class to run the SDK on a BLE stack it has no backend for.
/// The session drives it with these rules:
///
/// - `scan`, `connect`, `read`, `write`, `subscribe` and `unsubscribe` block
///   until done and are never called concurrently with each other.
/// - `disconnect` and `link_info` may be called at any time from any thread,
///   including while one of the calls above is blocked. `disconnect` must make
///   such a call return promptly (by throwing `Disconnected`).
/// - Incoming notifications are handed over with `deliver`, from any thread.
/// - An unexpected loss of the link is reported once with `notify_link_lost`.
///   Do not report a loss caused by `disconnect`, and do not deliver packets
///   of a connection after `disconnect` has returned.
/// - Failures are reported by throwing: `NotFound` (nothing to connect to),
///   `Disconnected` (no link), `Timeout`, or `TransportError`.
class Transport {
public:
    /// Called for each ring discovered during `scan`; return true to stop
    /// scanning early.
    using ScanFilter = std::function<bool(const Advertisement&)>;

    struct Listener {
        /// One notification payload and its arrival on `monotonic_now()`.
        std::function<void(Channel channel, Bytes data, double arrival_mono)> packet;
        /// The link dropped without `disconnect` having been called.
        std::function<void(const std::string& reason)> link_lost;
    };

    Transport() = default;
    Transport(const Transport&) = delete;
    Transport& operator=(const Transport&) = delete;
    virtual ~Transport();

    /// Discover rings by service UUID for up to `timeout`.
    virtual std::vector<Advertisement> scan(std::chrono::milliseconds timeout,
                                            const ScanFilter& stop_when = {}) = 0;

    /// Connect to the device at `address` and make every channel usable.
    virtual void connect(const std::string& address, std::chrono::milliseconds timeout) = 0;

    /// Drop the link if there is one. Idempotent.
    virtual void disconnect() = 0;

    /// Read the current value of a readable channel (`Info`, `Status`).
    virtual Bytes read(Channel channel, std::chrono::milliseconds timeout) = 0;

    /// Write with response (`Command`).
    virtual void write(Channel channel, const Bytes& data, std::chrono::milliseconds timeout) = 0;

    /// Enable notifications. Subscribing twice is not an error.
    virtual void subscribe(Channel channel) = 0;

    /// Disable notifications. Unsubscribing twice, or while disconnected, is
    /// not an error.
    virtual void unsubscribe(Channel channel) = 0;

    virtual LinkInfo link_info() const = 0;

    /// Install the receiver of packets and link-loss reports. Used by the
    /// session; an empty listener detaches it. Returns only after any callback
    /// that is running has finished.
    void set_listener(Listener listener);

protected:
    /// Hand a notification to the session, stamped with the current time.
    void deliver(Channel channel, Bytes data);
    /// Hand a notification to the session with an explicit arrival time on
    /// the `monotonic_now()` axis.
    void deliver(Channel channel, Bytes data, double arrival_mono);
    /// Report an unexpected loss of the link.
    void notify_link_lost(const std::string& reason = "LINK_LOST");

private:
    std::mutex listener_mutex_;
    Listener listener_;
};

/// The BLE backend built into this library for the current platform, or
/// `Unsupported` when there is none (the BlueZ backend exists on Linux only).
std::shared_ptr<Transport> make_default_transport();

/// Whether `make_default_transport` can succeed in this build.
bool has_default_transport() noexcept;

}  // namespace synosdk
