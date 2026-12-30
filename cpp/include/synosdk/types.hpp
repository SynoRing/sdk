// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <vector>

#include "synosdk/diagnostics.hpp"
#include "synosdk/errors.hpp"
#include "synosdk/quaternion.hpp"

namespace synosdk {

/// A raw protocol payload.
using Bytes = std::vector<std::uint8_t>;

/// Seconds on the host monotonic clock (`std::chrono::steady_clock`), the time
/// axis of every `*_mono` value in the SDK.
double monotonic_now() noexcept;

/// Seconds since the Unix epoch on the host wall clock, the axis of `t_host`.
double wall_now() noexcept;

/// `boot_id` as 16 lowercase hex digits, or an empty string for 0 (unknown).
std::string boot_id_hex(std::uint64_t boot_id);

/// Firmware stream modes.
enum class Profile : std::uint32_t {
    Idle = 0,      ///< No sensor subscriber; slow link.
    Realtime = 1,  ///< Control loops: small batches, shortest connection interval.
    Record = 2,    ///< Capture: large batches, device-side buffering across link stalls.
    Transfer = 3,  ///< Firmware update; streaming is paused.
    Custom = 4,    ///< Parameters from `CustomProfile`.
};

const char* to_string(Profile profile) noexcept;

enum class LogLevel : std::uint32_t { Debug = 0, Info = 1, Warning = 2, Error = 3 };

enum class WakeReason : std::uint32_t {
    PowerOn = 0,
    Touch = 1,
    Motion = 2,
    Charger = 3,
    Reset = 4,
    Unknown = 5,
};

enum class PowerAction : std::uint32_t {
    Standby = 0,
    Ship = 1,
    RebootSoft = 2,
    RebootHard = 3,
};

/// IMU sensor settings.
struct ImuConfig {
    std::uint32_t odr_hz = 240;
    std::uint32_t accel_fs_g = 4;
    std::uint32_t gyro_fs_dps = 2000;
    std::uint32_t batch_size = 2;
    /// On-device orientation output. Needs `Capabilities::orientation`.
    bool orientation = false;
};

inline bool operator==(const ImuConfig& a, const ImuConfig& b) noexcept {
    return a.odr_hz == b.odr_hz && a.accel_fs_g == b.accel_fs_g &&
           a.gyro_fs_dps == b.gyro_fs_dps && a.batch_size == b.batch_size &&
           a.orientation == b.orientation;
}
inline bool operator!=(const ImuConfig& a, const ImuConfig& b) noexcept { return !(a == b); }

/// Link parameters of `Profile::Custom`. Connection intervals are in 1.25 ms units.
struct CustomProfile {
    std::uint32_t batch_size = 2;
    std::uint32_t ci_min = 6;
    std::uint32_t ci_max = 12;
    std::uint32_t latency = 0;
    std::uint32_t phy = 2;
    std::uint32_t on_tx_full = 0;
    std::uint32_t buffer_ms = 0;
    /// Motion gate in dps, 0..100 (0 = off). While the gyro rests, the ring
    /// sends one averaged sample every 0.25 s instead of every batch.
    std::uint32_t motion_gate_dps = 0;
};

inline bool operator==(const CustomProfile& a, const CustomProfile& b) noexcept {
    return a.batch_size == b.batch_size && a.ci_min == b.ci_min && a.ci_max == b.ci_max &&
           a.latency == b.latency && a.phy == b.phy && a.on_tx_full == b.on_tx_full &&
           a.buffer_ms == b.buffer_ms && a.motion_gate_dps == b.motion_gate_dps;
}

/// Identity of a sensor detected by the firmware.
struct SensorInfo {
    std::string model;
    std::uint32_t id = 0;
    bool present = false;
    std::uint32_t electrodes = 0;
};

/// Settings the firmware accepts.
struct Capabilities {
    std::vector<std::uint32_t> odr_hz;
    std::vector<std::uint32_t> accel_fs_g;
    std::vector<std::uint32_t> gyro_fs_dps;
    std::uint32_t batch_min = 0;
    std::uint32_t batch_max = 0;
    std::vector<Profile> profiles;
    bool ota = false;
    bool hard_reset_on_battery = false;
    bool ship_on_battery = false;
    /// The ring can compute orientation (`ImuSample::orientation`).
    bool orientation = false;
    /// Orientation updates at `odr_hz` up to this rate; above it, values
    /// update at this rate and repeat between updates.
    std::uint32_t orientation_max_hz = 0;
    /// A Qvar electrode is wired (`ImuSample::qvar_mv`).
    bool qvar = false;
};

/// Static identity, read once per connection.
struct DeviceInfo {
    std::string serial;
    std::string model;
    std::string hw_revision;
    std::string fw_version;
    /// Protocol version as on the wire: `major * 10000 + minor * 100 + patch`
    /// (0.1.1 is 101). See `format_protocol_version`.
    std::uint32_t proto_version = 0;
    std::string address;  ///< Transport address the device was reached at.
    std::string name;
    SensorInfo imu;
    SensorInfo touch;
    Capabilities capabilities;
    std::uint64_t boot_id = 0;  ///< Random non-zero identity of the current boot; 0 = unknown.
};

/// Best-effort supply state. `supply_mv` is the regulated MCU supply, NOT the
/// cell voltage. `low` absent means unavailable; false means no warning has
/// been observed, not that the cell has ample charge.
struct Battery {
    /// Estimated state of charge, 1..100, from the cell voltage (there is no
    /// coulomb counter). Absent while the ring has no estimate.
    std::optional<int> percent;
    bool charging = false;
    bool vin_present = false;
    bool charge_done = false;
    std::optional<bool> low;
    std::optional<std::uint32_t> supply_mv;
    std::optional<bool> pmic_uvlo;
    std::uint32_t warning_sources = 0;  ///< Latched: bit 0 = VDD droop, bit 1 = PMIC UVLO.
};

/// Link parameters actually negotiated with the host.
struct LinkParams {
    double conn_interval_ms = 0.0;
    std::uint32_t latency = 0;
    std::uint32_t phy = 0;
};

/// Why the ring last woke and, when known, why it last turned off.
struct PowerState {
    WakeReason wake_reason = WakeReason::PowerOn;
    std::optional<PowerAction> last_off_reason;
};

/// Persistent idle and wake policy.
struct PowerPolicy {
    std::uint32_t idle_timeout_s = 600;
    bool wake_on_touch = true;
    bool wake_on_motion = true;
    bool low_battery_standby = true;
};

/// Touch tuning. `sensitivity`: 0 = 0.1, 1 = 0.2, 2 = 0.3, 3 = 0.4 pF per 50
/// counts (3 is the lowest gain). Changing it recalibrates the touch
/// controller: keep fingers off the strip until the call returns.
///
/// The two per-electrode lists (protocol 0.1.1 and later) hold six values
/// each, in the order of `TouchFrame::sensors` (physical left to right). In a
/// request an empty list keeps the ring's current values. A config read from
/// the ring carries both lists, or two empty ones when the ring has no
/// per-electrode tuning.
struct TouchConfig {
    std::uint32_t enter_threshold = 180;
    std::uint32_t hold_threshold = 140;
    std::uint32_t noise_floor = 50;
    std::uint32_t release_ms = 40;
    std::uint32_t sensitivity = 3;
    /// Added to `sensitivity` to give that electrode's setting in the touch
    /// controller; every sum must stay within 0..3. Changing an effective
    /// value recalibrates the controller like a `sensitivity` change.
    std::vector<std::int32_t> electrode_sensitivity_offset;
    /// Percent, 25..400, 100 = unchanged. The ring scales that electrode's
    /// count by it before the thresholds, the noise floor and the position
    /// are evaluated; `TouchFrame::sensors` stay unscaled.
    std::vector<std::uint32_t> electrode_gain_pct;
};

inline bool operator==(const TouchConfig& a, const TouchConfig& b) noexcept {
    return a.enter_threshold == b.enter_threshold && a.hold_threshold == b.hold_threshold &&
           a.noise_floor == b.noise_floor && a.release_ms == b.release_ms &&
           a.sensitivity == b.sensitivity &&
           a.electrode_sensitivity_offset == b.electrode_sensitivity_offset &&
           a.electrode_gain_pct == b.electrode_gain_pct;
}
inline bool operator!=(const TouchConfig& a, const TouchConfig& b) noexcept { return !(a == b); }

/// Dynamic device state.
struct DeviceStatus {
    Battery battery;
    std::chrono::milliseconds uptime{0};
    bool streaming = false;
    ImuConfig imu_config;
    Profile profile = Profile::Idle;
    LinkParams link;
    PowerState power;
    std::uint32_t drops = 0;  ///< Batches the firmware dropped since boot.
    std::optional<TouchConfig> touch_config;
    std::uint64_t boot_id = 0;
    std::string fw_version;
    /// Unstable diagnostic tier; absence does not mean "no faults".
    std::optional<diagnostics::PowerDiagnostics> power_diagnostics;
};

/// One IMU sample in physical units.
struct ImuSample {
    /// Device time axis, microseconds since the ring booted.
    std::uint64_t t_dev_us = 0;
    /// The same instant on the host wall clock, Unix seconds. NaN when the
    /// sample was decoded without a clock (`codec::decode_imu` alone).
    double t_host = std::numeric_limits<double>::quiet_NaN();
    Vec3 accel_g;   ///< Acceleration in g.
    Vec3 gyro_dps;  ///< Angular rate in degrees per second.
    /// Sensor-to-reference rotation; present only when orientation is enabled.
    std::optional<Quaternion> orientation;
    /// Potential at the Qvar electrode in millivolts, unfiltered, converted
    /// with the sensor's typical 78 counts per mV. Present only on a ring with
    /// `Capabilities::qvar`. The ring carries Qvar at IMU rates up to 240 Hz;
    /// at 480 and 960 Hz the value is 0.
    std::optional<double> qvar_mv;
};

/// A sequenced batch of samples, one BLE notification.
struct ImuBatch {
    std::uint64_t t_dev_us = 0;  ///< Device time of the first sample.
    double t_host = std::numeric_limits<double>::quiet_NaN();
    std::uint32_t seq = 0;
    std::uint32_t odr_hz = 0;
    /// First batch after a start, mode change or reconnection: a gap in `seq`
    /// before it is expected and is not counted as loss.
    bool stream_boundary = false;
    /// Sample spacing in microseconds used for the per-sample timestamps.
    double sample_period_us = 0.0;
    std::vector<ImuSample> samples;
    std::uint64_t boot_id = 0;
    /// Active clock calibration applied to `t_host`; 0 = passive estimate.
    std::uint32_t calibration_id = 0;
    std::optional<double> t_arrival_mono;  ///< Host monotonic arrival, seconds.
    std::optional<double> t_arrival_host;  ///< Arrival on the host wall clock, Unix seconds.
};

/// One frame of the capacitive touch strip.
struct TouchFrame {
    std::uint64_t t_dev_us = 0;
    double t_host = std::numeric_limits<double>::quiet_NaN();
    bool active = false;
    /// 0.0 (left) .. 1.0 (right); absent when there is no touch.
    std::optional<double> position;
    /// Raw difference counts per electrode, physical left to right.
    std::vector<std::int32_t> sensors;
    std::uint64_t boot_id = 0;
    std::uint32_t calibration_id = 0;
    std::optional<double> t_arrival_mono;
    std::optional<double> t_arrival_host;
};

/// A log line emitted by the firmware.
struct LogMessage {
    LogLevel level = LogLevel::Debug;
    std::uint64_t t_ms = 0;
    std::string text;
};

/// A ring seen while scanning.
struct Advertisement {
    std::string address;
    std::string name;  ///< Informational only; never used to select a device.
    std::optional<int> rssi_dbm;
};

/// Exponential reconnection delays.
struct ReconnectPolicy {
    bool enabled = true;
    double initial_backoff_s = 0.5;
    double max_backoff_s = 10.0;
    std::optional<unsigned> max_attempts;  ///< Absent = retry until closed.
};

/// Connection state change, delivered to `Ring::on_connection`.
struct ConnectionEvent {
    enum class Kind {
        Connected,     ///< The session is ready (again); streams have been restored.
        Disconnected,  ///< The link dropped. Reconnection follows unless it was deliberate.
        Reconnecting,  ///< A reconnection attempt is about to start.
        Failed,        ///< Reconnection has stopped for good; connect again.
    };
    Kind kind = Kind::Connected;
    std::string serial;         ///< Connected: serial of the device.
    std::uint64_t boot_id = 0;  ///< Connected: boot identity; a new value means the ring rebooted.
    /// Disconnected: LINK_LOST, STANDBY, SHIP, ... Failed: the error message.
    std::string reason;
    unsigned attempt = 0;  ///< Reconnecting: 1-based attempt number.
};

/// One round trip of an active clock calibration.
struct ClockProbe {
    double h0 = 0.0;        ///< Host monotonic seconds just before the command write.
    double h1 = 0.0;        ///< Host monotonic seconds at arrival of the reply.
    std::uint64_t d2 = 0;   ///< Device microseconds at entry of the command handler.
    std::uint64_t d3 = 0;   ///< Device microseconds just before the reply was queued.
    std::uint64_t boot_id = 0;
    bool selected = false;  ///< The probe the calibration was taken from.
};

/// Result of an active calibration. `uncertainty_us` is an estimate, not a
/// measured accuracy guarantee.
///
/// `host_monotonic_s = slope * device_seconds + intercept_s`, and `t_host`
/// adds `wall_delta_s`, fixed when the session was created so that wall-clock
/// steps do not move the sample time axis.
struct ClockSync {
    double offset_us = 0.0;  ///< Device midpoint minus host monotonic midpoint.
    double rtt_us = 0.0;     ///< Round trip of the selected probe, device processing removed.
    std::uint64_t boot_id = 0;
    std::uint32_t calibration_id = 0;
    double slope = 1.0;
    double intercept_s = 0.0;
    double wall_delta_s = 0.0;
    double calibrated_mono = 0.0;
    double uncertainty_us = 0.0;
    std::optional<double> drift_ppm;  ///< Present once drift has been fitted.
    std::vector<ClockProbe> probes;
};

enum class ClockQuality {
    Unsynced,  ///< No active calibration; `t_host` comes from packet arrival times.
    Syncing,   ///< A calibration is in progress.
    Synced,    ///< Calibrated less than 60 s ago.
    Stale,     ///< Calibrated more than 60 s ago.
};

/// Snapshot of the device-to-host clock mapping.
struct ClockState {
    ClockQuality quality = ClockQuality::Unsynced;
    std::optional<ClockSync> calibration;
    std::uint64_t boot_id = 0;
    std::optional<double> age_s;
    /// Calibration uncertainty plus a 1000 ppm hold-over allowance for its age.
    std::optional<double> uncertainty_us;
    std::string error;  ///< Why the last calibration failed; empty if it did not.
    double wall_clock_step_s = 0.0;
    double monotonic_correction_us = 0.0;
};

/// Latency percentiles in milliseconds.
struct Percentiles {
    double p50 = 0.0;
    double p90 = 0.0;
    double p99 = 0.0;
};

/// Loss and timing figures of an IMU stream.
struct StreamStats {
    double rate_hz = 0.0;              ///< Samples per second actually received.
    std::uint64_t drops = 0;           ///< Batches lost before reaching the host (sequence gaps).
    std::uint64_t queue_overflow = 0;  ///< Batches discarded on the host because nobody popped them.
    std::uint64_t boundaries = 0;      ///< Stream boundaries seen.
    Percentiles latency_ms;            ///< Arrival time minus mapped sample time.
};

}  // namespace synosdk
