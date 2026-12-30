// SPDX-License-Identifier: Apache-2.0
//
// Small pieces shared by every layer: errors, names, time, logging, the
// transport base class and the diagnostics helpers.
#include <chrono>
#include <cstdio>
#include <memory>
#include <mutex>
#include <utility>

#include "log.hpp"
#include "synosdk/diagnostics.hpp"
#include "synosdk/errors.hpp"
#include "synosdk/transport.hpp"
#include "synosdk/types.hpp"
#include "synosdk/version.hpp"

namespace synosdk {

// --- errors ---------------------------------------------------------------

const char* to_string(AckStatus status) noexcept {
    switch (status) {
        case AckStatus::Ok: return "ACK_OK";
        case AckStatus::Invalid: return "ACK_ERR_INVALID";
        case AckStatus::Unsupported: return "ACK_ERR_UNSUPPORTED";
        case AckStatus::Busy: return "ACK_ERR_BUSY";
        case AckStatus::Range: return "ACK_ERR_RANGE";
    }
    return "ACK_UNKNOWN";
}

namespace {

/// "0.1.x" for a range that is exactly one compatible series, otherwise the
/// single version or both ends.
std::string range_text(std::uint32_t lo, std::uint32_t hi) {
    if (lo == hi) {
        return format_protocol_version(lo);
    }
    if (lo % 100 == 0 && hi == lo + 99) {
        return std::to_string(lo / 10000) + "." + std::to_string(lo / 100 % 100) + ".x";
    }
    return format_protocol_version(lo) + " to " + format_protocol_version(hi);
}

std::string mismatch_text(std::uint32_t sdk_min, std::uint32_t sdk_max, std::uint32_t device) {
    return "Protocol mismatch: the ring speaks protocol " + format_protocol_version(device) +
           ", this SDK supports " + range_text(sdk_min, sdk_max) +
           (device < sdk_min ? ": update the firmware." : ": update the SDK.");
}

}  // namespace

std::string format_protocol_version(std::uint32_t wire_value) {
    return std::to_string(wire_value / 10000) + "." + std::to_string(wire_value / 100 % 100) +
           "." + std::to_string(wire_value % 100);
}

ProtocolMismatch::ProtocolMismatch(std::uint32_t sdk_min, std::uint32_t sdk_max,
                                   std::uint32_t device)
    : Error(mismatch_text(sdk_min, sdk_max, device)),
      sdk_min_(sdk_min),
      sdk_max_(sdk_max),
      device_(device),
      upgrade_(device < sdk_min ? Upgrade::Firmware : Upgrade::Sdk) {}

CommandError::CommandError(AckStatus status, std::string detail)
    : Error(std::string("Device rejected command (") + to_string(status) + "): " + detail),
      status_(status),
      detail_(std::move(detail)) {}

// --- names and time -------------------------------------------------------

const char* to_string(Profile profile) noexcept {
    switch (profile) {
        case Profile::Idle: return "idle";
        case Profile::Realtime: return "realtime";
        case Profile::Record: return "record";
        case Profile::Transfer: return "transfer";
        case Profile::Custom: return "custom";
    }
    return "unknown";
}

const char* to_string(Channel channel) noexcept {
    switch (channel) {
        case Channel::Imu: return "imu";
        case Channel::Status: return "status";
        case Channel::Command: return "command";
        case Channel::Event: return "event";
        case Channel::Touch: return "touch";
        case Channel::Info: return "info";
    }
    return "unknown";
}

std::string characteristic_uuid(Channel channel) {
    char text[40];
    std::snprintf(text, sizeof(text), "f3a100%02x-5b2e-4c7d-9a6f-1e8c2d4b7a90",
                  static_cast<unsigned>(channel));
    return text;
}

double monotonic_now() noexcept {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

double wall_now() noexcept {
    return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::string boot_id_hex(std::uint64_t boot_id) {
    if (boot_id == 0) {
        return {};
    }
    char text[17];
    std::snprintf(text, sizeof(text), "%016llx", static_cast<unsigned long long>(boot_id));
    return text;
}

// --- logging --------------------------------------------------------------

namespace {

void default_log_handler(LogLevel level, const std::string& message) {
    if (level == LogLevel::Warning || level == LogLevel::Error) {
        std::fprintf(stderr, "synosdk: %s: %s\n", level == LogLevel::Error ? "error" : "warning",
                     message.c_str());
    }
}

std::mutex& log_mutex() {
    static std::mutex mutex;
    return mutex;
}

std::shared_ptr<const LogHandler>& log_handler() {
    static std::shared_ptr<const LogHandler> handler =
        std::make_shared<const LogHandler>(default_log_handler);
    return handler;
}

}  // namespace

void set_log_handler(LogHandler handler) {
    auto next = std::make_shared<const LogHandler>(std::move(handler));
    std::lock_guard<std::mutex> lock(log_mutex());
    log_handler() = std::move(next);
}

namespace detail {

void log(LogLevel level, const std::string& message) {
    std::shared_ptr<const LogHandler> handler;
    {
        std::lock_guard<std::mutex> lock(log_mutex());
        handler = log_handler();
    }
    if (handler && *handler) {
        try {
            (*handler)(level, message);
        } catch (...) {
            // A log handler must not be able to take the SDK down.
        }
    }
}

}  // namespace detail

// --- transport base -------------------------------------------------------

Transport::~Transport() = default;

void Transport::set_listener(Listener listener) {
    std::lock_guard<std::mutex> lock(listener_mutex_);
    listener_ = std::move(listener);
}

void Transport::deliver(Channel channel, Bytes data) {
    deliver(channel, std::move(data), monotonic_now());
}

void Transport::deliver(Channel channel, Bytes data, double arrival_mono) {
    std::lock_guard<std::mutex> lock(listener_mutex_);
    if (listener_.packet) {
        listener_.packet(channel, std::move(data), arrival_mono);
    }
}

void Transport::notify_link_lost(const std::string& reason) {
    std::lock_guard<std::mutex> lock(listener_mutex_);
    if (listener_.link_lost) {
        listener_.link_lost(reason);
    }
}

// --- diagnostics ----------------------------------------------------------

namespace diagnostics {

std::optional<std::uint8_t> PowerDiagnostics::register_value(std::size_t index) const {
    if (index >= register_count) {
        throw InvalidArgument("PowerDiagnostics register index " + std::to_string(index) +
                              " is out of range (0..10)");
    }
    if (schema_version == 1 && raw_presence == PowerRawPresence::Full && raw_registers &&
        raw_registers->size() == register_count && (register_valid_mask & (1u << index)) != 0) {
        return (*raw_registers)[index];
    }
    return std::nullopt;
}

std::vector<std::string> PowerDiagnostics::contract_errors() const {
    std::vector<std::string> errors;
    if (schema_version != 1) {
        errors.emplace_back("unsupported_schema_version");
    }
    if (raw_presence == PowerRawPresence::Full) {
        if (!raw_registers || raw_registers->size() != register_count) {
            errors.emplace_back("full_raw_length");
        }
    } else if (raw_presence == PowerRawPresence::Omitted) {
        if (raw_registers && !raw_registers->empty()) {
            errors.emplace_back("omitted_raw_nonempty");
        }
    } else {
        errors.emplace_back("unknown_raw_presence");
    }
    return errors;
}

}  // namespace diagnostics
}  // namespace synosdk
