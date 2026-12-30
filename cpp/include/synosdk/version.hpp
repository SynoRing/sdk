// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>
#include <string>

#define SYNOSDK_VERSION_MAJOR 0
#define SYNOSDK_VERSION_MINOR 1
#define SYNOSDK_VERSION_PATCH 0
#define SYNOSDK_VERSION_STRING "0.1.0"

namespace synosdk {

/// SDK version, "major.minor.patch".
inline constexpr const char* version = SYNOSDK_VERSION_STRING;

/// Protocol version this SDK was built for, "major.minor.patch".
///
/// On the wire (`DeviceInfo.proto_version`) a protocol version is one number,
/// `major * 10000 + minor * 100 + patch`; 0.1.1 is 101. Additive protocol
/// changes raise the patch number, incompatible ones the minor number while
/// the major number is 0 (and the major number after that).
inline constexpr const char* protocol_version = "0.1.1";

/// `protocol_version` as it appears on the wire.
inline constexpr std::uint32_t protocol_version_number = 101;

/// Inclusive range of `DeviceInfo.proto_version` wire values this SDK can talk
/// to: every 0.1.x. A device outside the range fails the handshake with
/// `ProtocolMismatch`; below it the firmware is too old, above it the SDK is.
inline constexpr std::uint32_t protocol_version_min = 100;
inline constexpr std::uint32_t protocol_version_max = 199;

/// Format a wire value as "major.minor.patch": 100 -> "0.1.0", 3 -> "0.0.3",
/// 10203 -> "1.2.3".
std::string format_protocol_version(std::uint32_t wire_value);

}  // namespace synosdk
