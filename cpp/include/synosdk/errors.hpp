// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>
#include <stdexcept>
#include <string>

namespace synosdk {

/// Status carried by a device acknowledgement (`Ack.status` on the wire).
enum class AckStatus : std::uint32_t {
    Ok = 0,
    Invalid = 1,
    Unsupported = 2,
    Busy = 3,
    Range = 4,
};

/// Wire name of an acknowledgement status ("ACK_ERR_RANGE"), or "ACK_UNKNOWN".
const char* to_string(AckStatus status) noexcept;

/// Base class of every exception thrown by the SDK.
class Error : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

/// No matching ring was found before the scan timeout.
class NotFound : public Error {
public:
    using Error::Error;
};

/// The connection is down or was lost. Commands in flight are not retried.
class Disconnected : public Error {
public:
    using Error::Error;
};

/// The device reached on (re)connection reports another serial number.
class IdentityChanged : public Error {
public:
    using Error::Error;
};

/// Firmware and SDK protocol versions do not overlap.
///
/// The versions are wire values (`major * 10000 + minor * 100 + patch`, so
/// 0.1.0 is 100); `format_protocol_version` turns one into "major.minor.patch".
/// `what()` shows them dotted and names the side to update.
class ProtocolMismatch : public Error {
public:
    /// Which side has to be updated to make the pair work: the firmware when
    /// the ring is below the supported range, the SDK when it is above.
    enum class Upgrade { Firmware, Sdk };

    ProtocolMismatch(std::uint32_t sdk_min, std::uint32_t sdk_max, std::uint32_t device);

    /// Lowest and highest wire value the SDK accepts.
    std::uint32_t sdk_min() const noexcept { return sdk_min_; }
    std::uint32_t sdk_max() const noexcept { return sdk_max_; }
    /// Wire value the ring reported.
    std::uint32_t device() const noexcept { return device_; }
    Upgrade upgrade() const noexcept { return upgrade_; }

private:
    std::uint32_t sdk_min_, sdk_max_, device_;
    Upgrade upgrade_;
};

/// A device response did not arrive in time.
class Timeout : public Error {
public:
    using Error::Error;
};

/// The device rejected a command (`Ack.status != ACK_OK`).
class CommandError : public Error {
public:
    CommandError(AckStatus status, std::string detail);

    AckStatus status() const noexcept { return status_; }
    const std::string& detail() const noexcept { return detail_; }

private:
    AckStatus status_;
    std::string detail_;
};

/// Conflicting use: a second IMU stream on one connection, or a blocking call
/// made from inside an SDK callback.
class Busy : public Error {
public:
    using Error::Error;
};

/// The device or this build of the SDK lacks the requested feature.
class Unsupported : public Error {
public:
    using Error::Error;
};

/// An argument failed local validation; nothing was sent to the device.
class InvalidArgument : public Error {
public:
    using Error::Error;
};

/// A payload could not be decoded as the expected protocol message.
class DecodeError : public Error {
public:
    using Error::Error;
};

/// A transport backend failed for a reason other than loss of the link.
class TransportError : public Error {
public:
    using Error::Error;
};

}  // namespace synosdk
