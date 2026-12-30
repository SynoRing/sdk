// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <variant>

#include "synosdk/clock.hpp"
#include "synosdk/types.hpp"

namespace synosdk {

/// The only boundary between protocol bytes and the SDK's own types.
///
/// Decoders take one complete payload (the value of one read or notification)
/// and throw `DecodeError` when it is not a valid message. They are pure: the
/// host timestamps of IMU and touch data are filled in separately by
/// `stamp`, which needs the session's `DeviceClock`.
///
/// Unit conversion, identical to the reference implementation:
///
/// - accel [g]   = raw * {2: 0.000061, 4: 0.000122, 8: 0.000244, 16: 0.000488}[accel_fs_g]
/// - gyro [dps]  = raw * {250: 0.00875, 500: 0.0175, 1000: 0.035, 2000: 0.07}[gyro_fs_dps]
/// - sample k of a batch has `t_dev_us = batch.t_dev_us + round(k * period)`,
///   `period = sample_period_us` when non-zero, else `1e6 / odr_hz`, in double
///   arithmetic, rounding halves to even
/// - touch position = raw / 1000 when active and raw >= 0, else absent
/// - orientation component = int16 / 32767, `w = sqrt(max(0, 1 - x*x - y*y - z*z))`
/// - Qvar [mV]   = raw / 78
namespace codec {

struct Ack {
    std::uint32_t req_id = 0;
    AckStatus status = AckStatus::Ok;
    std::string detail;
};

struct ProfileApplied {
    Profile profile = Profile::Idle;
    std::uint32_t ci_actual = 0;  ///< Connection interval in 1.25 ms units.
    std::uint32_t latency_actual = 0;
    std::uint32_t phy_actual = 0;
    std::uint32_t req_id = 0;     ///< 0 for transitions the ring made by itself.
};

struct TimeReply {
    std::uint32_t req_id = 0;
    std::uint64_t t_dev_us = 0;     ///< T2: entry of the command handler.
    std::uint64_t t_dev_tx_us = 0;  ///< T3: just before the reply was queued.
    std::uint64_t boot_id = 0;
};

/// One message of the event channel; `std::monostate` for an event kind this
/// SDK does not know.
using Event = std::variant<std::monostate, Ack, LogMessage, ProfileApplied, TimeReply>;

struct StartStream {};
struct StopStream {};
struct GetDeviceStatus {};
struct GetDeviceTime {};
struct SetImuConfig {
    ImuConfig config;
};
struct SetStreamProfile {
    Profile profile = Profile::Idle;
    std::optional<CustomProfile> custom;
};
struct SetDeviceName {
    std::string name;
};
struct PowerCommand {
    PowerAction action = PowerAction::Standby;
};
struct SetPowerPolicy {
    PowerPolicy policy;
};
struct SetTouchConfig {
    TouchConfig config;
};
struct RecalibrateTouch {};

/// One command; `std::monostate` only appears when decoding a command kind
/// this SDK does not know.
using Command = std::variant<std::monostate, StartStream, StopStream, SetImuConfig,
                             GetDeviceStatus, SetStreamProfile, SetDeviceName, GetDeviceTime,
                             PowerCommand, SetPowerPolicy, SetTouchConfig, RecalibrateTouch>;

/// Wire name of the command ("set_imu_config"), "unknown" for `monostate`.
const char* command_name(const Command& command) noexcept;

/// Scale factors of the unit conversion; throw `InvalidArgument` for a
/// full-scale value the conversion table does not contain.
double accel_scale_g(std::uint32_t accel_fs_g);
double gyro_scale_dps(std::uint32_t gyro_fs_dps);

/// Raw counts of `ImuSample.qvar` per millivolt at the electrode (typical).
inline constexpr double qvar_lsb_per_mv = 78.0;

DeviceInfo decode_info(const std::uint8_t* data, std::size_t size, const std::string& address = {});
DeviceStatus decode_status(const std::uint8_t* data, std::size_t size);

/// Decode an IMU batch into physical units and per-sample device timestamps.
/// `config` supplies the full-scale ranges in force (`DeviceStatus::imu_config`).
/// Host times are left unset. A batch with neither `sample_period_us` nor
/// `odr_hz`, or with a negative or non-finite period, is a `DecodeError`.
/// Orientation is decoded when it holds exactly 6 bytes per sample and is
/// otherwise left absent for the whole batch. `qvar` says whether the ring
/// has a Qvar electrode (`Capabilities::qvar`); without it
/// `ImuSample::qvar_mv` is left absent.
ImuBatch decode_imu(const std::uint8_t* data, std::size_t size, const ImuConfig& config,
                    bool qvar = false);

/// Decode a touch frame; host times are left unset.
TouchFrame decode_touch(const std::uint8_t* data, std::size_t size);

Event decode_event(const std::uint8_t* data, std::size_t size);

/// Serialize a command. Throws `InvalidArgument` for `monostate`, for a
/// device name longer than the protocol allows (26 bytes) and for a
/// per-electrode touch list the wire format cannot hold (more than six
/// entries, an offset outside -128..127 or a gain above 65535).
Bytes encode_command(std::uint32_t req_id, const Command& command);

/// Parse a command, for simulators and custom transports.
struct DecodedCommand {
    std::uint32_t req_id = 0;
    Command command;
};
DecodedCommand decode_command(const std::uint8_t* data, std::size_t size);

inline DeviceInfo decode_info(const Bytes& data, const std::string& address = {}) {
    return decode_info(data.data(), data.size(), address);
}
inline DeviceStatus decode_status(const Bytes& data) {
    return decode_status(data.data(), data.size());
}
inline ImuBatch decode_imu(const Bytes& data, const ImuConfig& config, bool qvar = false) {
    return decode_imu(data.data(), data.size(), config, qvar);
}
inline TouchFrame decode_touch(const Bytes& data) {
    return decode_touch(data.data(), data.size());
}
inline Event decode_event(const Bytes& data) { return decode_event(data.data(), data.size()); }
inline DecodedCommand decode_command(const Bytes& data) {
    return decode_command(data.data(), data.size());
}

/// Fill in the host timestamps of a decoded batch and feed the passive clock
/// estimator. `force_boundary` marks the first batch after a reconnection.
/// Returns false when the batch belongs to a superseded boot and must be
/// dropped.
bool stamp(ImuBatch& batch, DeviceClock& clock, double arrival_mono, bool force_boundary = false);

/// Fill in the host timestamps of a decoded touch frame. Returns false when
/// the frame belongs to a superseded boot.
bool stamp(TouchFrame& frame, DeviceClock& clock, double arrival_mono);

}  // namespace codec
}  // namespace synosdk
