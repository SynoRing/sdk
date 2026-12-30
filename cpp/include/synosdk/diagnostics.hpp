// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace synosdk {

/// Diagnostic tier. UNSTABLE: the protocol makes no compatibility promise for
/// these messages, and neither does this namespace. Types, fields and meanings
/// may change in any release, including patch releases. Use them for support
/// tooling and bring-up, not in product logic.
///
/// Enumerations keep the numeric value received from the device: a value the
/// SDK does not know is preserved, not mapped to a default.
namespace diagnostics {

enum class PowerInputState : std::uint32_t { Unknown = 0, Valid = 1, NotValid = 2 };

enum class PowerChargeState : std::uint32_t {
    Unknown = 0,
    NoValidInput = 1,
    Inhibited = 2,
    DoneReported = 3,
    CvReported = 4,
    PossibleCharging = 5,
    FaultUnresolved = 6,
};

enum class PowerRawPresence : std::uint32_t {
    Unknown = 0,
    Omitted = 1,  ///< Compact form: `raw_registers` is absent, never zero-filled.
    Full = 2,     ///< Exactly 11 bytes; each slot still needs `register_valid_mask`.
};

/// Bit values of `PowerDiagnostics::reason_mask`; not mutually exclusive.
enum PowerReason : std::uint32_t {
    PowerReasonNoValidInput = 1u << 0,
    PowerReasonChargerDisabled = 1u << 1,
    PowerReasonCeUnknown = 1u << 2,
    PowerReasonDoneReported = 1u << 3,
    PowerReasonCvReported = 1u << 4,
    PowerReasonTsEnabled = 1u << 5,
    PowerReasonTsHot = 1u << 6,
    PowerReasonTsWarm = 1u << 7,
    PowerReasonTsCool = 1u << 8,
    PowerReasonTsCold = 1u << 9,
    PowerReasonTsOpen = 1u << 10,
    PowerReasonBatUvlo = 1u << 11,
    PowerReasonBatOcp = 1u << 12,
    PowerReasonVinOvp = 1u << 13,
    PowerReasonThermalRegulation = 1u << 14,
    PowerReasonVinDpm = 1u << 15,
    PowerReasonDppm = 1u << 16,
    PowerReasonInputCurrentLimit = 1u << 17,
    PowerReasonIoError = 1u << 18,
    PowerReasonHistoryIncomplete = 1u << 19,
    PowerReasonTsConfigUnknown = 1u << 20,
    PowerReasonSafetyTimerEvent = 1u << 21,
    PowerReasonI2cWatchdogEvent = 1u << 22,
    PowerReasonLdoOcpEvent = 1u << 23,
};

enum class BootCaptureStage : std::uint32_t {
    Unknown = 0,
    EarlyApplication = 1,  ///< Before the application clears; a bootloader may have consumed evidence.
    LateApplication = 2,   ///< Fallback; an earlier application stage may have consumed evidence.
};

enum class PowerCheckpointKind : std::uint32_t {
    Unknown = 0,
    BootCaptured = 1,
    Running = 2,
    PowerAction = 3,
};

enum class PowerCheckpointSource : std::uint32_t { Unknown = 0, RetainedRam = 1, Nvs = 2 };

enum class DiagnosticPowerAction : std::uint32_t {
    Unknown = 0,
    Standby = 1,
    Ship = 2,
    RebootSoft = 3,
    RebootHard = 4,
};

enum class PowerActionOutcome : std::uint32_t {
    Unknown = 0,
    Requested = 1,
    Completed = 2,  ///< Software hand-off completed; not proof of physical power loss.
    Failed = 3,
    Cancelled = 4,
};

/// Validated evidence about the previous boot; not proof of physical power loss.
struct PowerCheckpoint {
    std::uint64_t boot_id = 0;  ///< Identity of the previous boot.
    std::uint32_t checkpoint_seq = 0;
    std::uint64_t t_dev_us = 0;  ///< On the previous boot's time axis.
    PowerCheckpointKind kind = PowerCheckpointKind::Unknown;
    DiagnosticPowerAction power_action = DiagnosticPowerAction::Unknown;
    PowerActionOutcome action_outcome = PowerActionOutcome::Unknown;
    std::int32_t action_error = 0;  ///< Negative errno when Failed; zero is not evidence of success.
    PowerCheckpointSource source = PowerCheckpointSource::Unknown;
};

/// Raw reset and latch evidence with explicit validity; a valid zero is distinct from unknown.
struct BootDiagnostics {
    std::uint32_t resetreas_raw = 0;
    bool resetreas_valid = false;
    std::uint32_t gpio_latch_p0 = 0;
    std::uint32_t gpio_latch_p1 = 0;
    std::uint32_t gpio_latch_valid_mask = 0;  ///< Bit 0 = P0, bit 1 = P1.
    BootCaptureStage capture_stage = BootCaptureStage::Unknown;
    std::optional<PowerCheckpoint> previous_checkpoint;  ///< Absent without validated prior evidence.
};

/// Cached PMIC evidence carried in `DeviceStatus`. It does not measure current.
struct PowerDiagnostics {
    /// Number of register slots in the FULL raw form.
    static constexpr std::size_t register_count = 11;

    std::uint32_t schema_version = 0;  ///< This contract is 1; unrelated to the protocol version.
    std::uint32_t sample_seq = 0;      ///< Starts at 1; 0 means no completed poll.
    std::uint64_t t_dev_us = 0;        ///< Poll start on the current boot's time axis.
    /// Register bytes in the order 00,01,02,03,04,05,06,17,35,36,37 (hex).
    /// Absent when empty on the wire and `raw_presence` is not Full.
    std::optional<std::vector<std::uint8_t>> raw_registers;
    std::uint32_t register_valid_mask = 0;
    std::int32_t io_error = 0;  ///< First negative errno of this poll, 0 if none; not a register value.
    std::uint32_t io_error_count = 0;
    std::uint32_t flags_since_boot = 0;
    bool history_complete = false;
    PowerInputState input_state = PowerInputState::Unknown;
    PowerChargeState charge_state = PowerChargeState::Unknown;
    std::uint32_t reason_mask = 0;  ///< `PowerReason` bits.
    std::uint32_t transition_seq = 0;
    std::optional<BootDiagnostics> boot;
    std::uint64_t t_dev_end_us = 0;
    PowerRawPresence raw_presence = PowerRawPresence::Unknown;

    /// Value of register slot `index` (0..10), only when the message is a
    /// schema 1 FULL sample of length 11 and the slot's validity bit is set.
    /// Throws `InvalidArgument` when `index` is out of range.
    std::optional<std::uint8_t> register_value(std::size_t index) const;

    /// Contract violations found in this message, as stable short identifiers:
    /// "unsupported_schema_version", "full_raw_length", "omitted_raw_nonempty",
    /// "unknown_raw_presence". Empty when the message is well formed.
    std::vector<std::string> contract_errors() const;
};

}  // namespace diagnostics
}  // namespace synosdk
