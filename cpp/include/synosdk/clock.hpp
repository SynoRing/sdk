// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "synosdk/types.hpp"

namespace synosdk {

/// Maps the ring's time axis (`t_dev_us`, microseconds since boot) onto host
/// time. IMU and touch share one axis and therefore one clock.
///
/// Two estimators cooperate:
///
/// - Passive: every notification gives a pair (device time, arrival time).
///   Delay only ever makes a packet late, so the lower envelope of
///   `arrival - slope * device` over ~2 s windows estimates the offset, and a
///   regression over those window minima estimates drift. Corrections are
///   slewed so mapped times stay monotonic.
/// - Active: `calibrate` takes four-timestamp round trips (see `ClockProbe`),
///   picks the one with the least link delay, and fits drift across
///   calibrations spaced at least 10 s apart. Once an active calibration
///   exists, packet arrivals no longer move the mapping.
///
/// The class is not thread-safe; `Ring` guards its instance. Host times are
/// seconds on `monotonic_now()`; `map` returns Unix seconds.
class DeviceClock {
public:
    /// Anchor the wall clock now: `wall_delta = wall_now() - monotonic_now()`.
    DeviceClock();
    /// Use a fixed wall-clock anchor (deterministic tests, replay).
    explicit DeviceClock(double wall_delta_s);

    /// Forget the offset and any active calibration; keep the learned drift.
    void reset();

    /// Switch to `boot_id` if it is new, resetting the mapping and the drift.
    /// Returns false for a boot that has already been superseded: its delayed
    /// packets must be ignored. A zero `boot_id` is "unknown" and changes
    /// nothing.
    bool set_boot(std::uint64_t boot_id);

    /// Forget the boot identity (a device that does not report one).
    void clear_boot();

    /// Feed one passive observation: the device time of the newest sample in
    /// a notification and the notification's arrival time.
    void observe(std::int64_t t_dev_us, double arrival_mono);

    /// Device time to host wall-clock seconds. Samples mapped in device order
    /// never go backwards in host time.
    double map(std::int64_t t_dev_us);

    /// Active calibration from four-timestamp probes of the current boot.
    /// Throws `InvalidArgument` when no probe is usable.
    ClockSync calibrate(const std::vector<ClockProbe>& probes);

    /// Calibration and current quality estimate at host monotonic time `now`.
    ClockState snapshot(double now_mono) const;
    ClockState snapshot() const;

    double wall_delta() const noexcept { return wall_delta_; }
    double slope() const noexcept { return slope_; }
    std::optional<double> offset() const noexcept { return offset_; }
    std::uint64_t boot_id() const noexcept { return boot_id_; }
    const std::optional<ClockSync>& calibration() const noexcept { return calibration_; }

    /// Bookkeeping used by the session while a calibration is running or failed.
    void set_syncing(bool syncing) noexcept { syncing_ = syncing; }
    void set_error(std::string error) { error_ = std::move(error); }

private:
    struct Point {
        double dev;   // device seconds
        double host;  // host monotonic seconds
    };
    struct ActivePoint {
        double x;      // device midpoint, seconds
        double y;      // host midpoint, seconds
        double delay;  // link delay of the selected probe, seconds
    };
    static constexpr std::size_t max_points = 30;

    double wall_delta_;
    double slope_ = 1.0;
    std::optional<double> offset_;
    std::deque<Point> points_;
    std::optional<double> window_;
    std::optional<Point> lowest_;
    std::optional<std::int64_t> last_dev_;
    double last_host_ = 0.0;
    std::uint64_t boot_id_ = 0;
    std::uint32_t calibration_id_ = 0;
    std::optional<ClockSync> calibration_;
    bool syncing_ = false;
    std::string error_;
    std::deque<ActivePoint> active_points_;
    std::set<std::uint64_t> retired_boots_;
    double monotonic_correction_us_ = 0.0;
};

}  // namespace synosdk
