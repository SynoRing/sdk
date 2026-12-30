// SPDX-License-Identifier: Apache-2.0
//
// Device-to-host clock mapping. The arithmetic follows the reference
// implementation statement by statement so both produce the same mapping
// from the same observations.
#include "synosdk/clock.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

namespace synosdk {

DeviceClock::DeviceClock() : DeviceClock(wall_now() - monotonic_now()) {}

DeviceClock::DeviceClock(double wall_delta_s) : wall_delta_(wall_delta_s) {}

void DeviceClock::reset() {
    offset_.reset();
    window_.reset();
    lowest_.reset();
    last_dev_.reset();
    last_host_ = 0.0;
    points_.clear();
    active_points_.clear();
    calibration_.reset();
    monotonic_correction_us_ = 0.0;
}

bool DeviceClock::set_boot(std::uint64_t boot_id) {
    if (boot_id == 0 || boot_id == boot_id_) {
        return true;
    }
    if (retired_boots_.count(boot_id) != 0) {
        return false;
    }
    if (boot_id_ != 0) {
        retired_boots_.insert(boot_id_);
    }
    reset();
    slope_ = 1.0;
    boot_id_ = boot_id;
    error_.clear();
    return true;
}

void DeviceClock::clear_boot() { boot_id_ = 0; }

ClockState DeviceClock::snapshot() const { return snapshot(monotonic_now()); }

ClockState DeviceClock::snapshot(double now_mono) const {
    ClockState state;
    state.calibration = calibration_;
    state.boot_id = boot_id_;
    state.error = error_;
    state.wall_clock_step_s = wall_now() - monotonic_now() - wall_delta_;
    state.monotonic_correction_us = monotonic_correction_us_;
    if (calibration_) {
        const double age = std::max(0.0, now_mono - calibration_->calibrated_mono);
        state.age_s = age;
        state.quality = age > 60.0 ? ClockQuality::Stale : ClockQuality::Synced;
        // Conservative hold-over allowance (1000 ppm), not a hardware specification.
        state.uncertainty_us =
            calibration_->uncertainty_us + age * 1000.0 + monotonic_correction_us_;
    }
    if (syncing_) {
        state.quality = ClockQuality::Syncing;
    }
    return state;
}

ClockSync DeviceClock::calibrate(const std::vector<ClockProbe>& probes) {
    struct Valid {
        double delay;
        ClockProbe probe;
    };
    std::vector<Valid> valid;
    for (const ClockProbe& p : probes) {
        if (p.boot_id != boot_id_ || p.d3 < p.d2 || p.h1 < p.h0) {
            continue;
        }
        // Link delay: the host round trip minus the time the ring spent
        // between receiving the command and queueing the reply.
        const double delay = p.h1 - p.h0 - slope_ * static_cast<double>(p.d3 - p.d2) / 1e6;
        if (delay < -2.0 / 32768.0 || delay > 2.0) {
            continue;
        }
        valid.push_back({std::max(0.0, delay), p});
    }
    if (valid.empty()) {
        throw InvalidArgument("No valid four-timestamp probes for the current boot");
    }
    std::size_t best = 0;
    for (std::size_t i = 1; i < valid.size(); ++i) {
        if (valid[i].delay < valid[best].delay) {
            best = i;
        }
    }
    const double delay = valid[best].delay;
    const ClockProbe& b = valid[best].probe;
    const double x = static_cast<double>(b.d2 + b.d3) / 2e6;
    const double y = (b.h0 + b.h1) / 2.0;
    // Bursts of manual calibrations must not overweight one instant in the
    // long-term drift fit.
    if (active_points_.empty() || x - active_points_.back().x >= 10.0) {
        active_points_.push_back({x, y, delay});
        if (active_points_.size() > max_points) {
            active_points_.pop_front();
        }
    }
    std::optional<double> drift;
    double residual = 0.0;
    if (active_points_.size() >= 3 && x - active_points_.front().x >= 60.0) {
        std::vector<double> weights;
        weights.reserve(active_points_.size());
        double total = 0.0;
        for (const ActivePoint& p : active_points_) {
            const double d = std::max(p.delay, 0.001);
            const double w = 1.0 / (d * d);
            weights.push_back(w);
            total += w;
        }
        double xm = 0.0;
        double ym = 0.0;
        for (std::size_t i = 0; i < active_points_.size(); ++i) {
            xm += weights[i] * active_points_[i].x;
            ym += weights[i] * active_points_[i].y;
        }
        xm /= total;
        ym /= total;
        double den = 0.0;
        double num = 0.0;
        for (std::size_t i = 0; i < active_points_.size(); ++i) {
            const double dx = active_points_[i].x - xm;
            den += weights[i] * (dx * dx);
            num += weights[i] * dx * (active_points_[i].y - ym);
        }
        if (den != 0.0) {
            slope_ = std::max(0.999, std::min(1.001, num / den));
            drift = (slope_ - 1.0) * 1e6;
            for (const ActivePoint& p : active_points_) {
                residual = std::max(residual, std::fabs(p.y - (y + slope_ * (p.x - x))));
            }
        }
    }
    offset_ = y - slope_ * x;
    calibration_id_ += 1;

    ClockSync sync;
    sync.offset_us = (x - y) * 1e6;
    sync.rtt_us = delay * 1e6;
    sync.boot_id = boot_id_;
    sync.calibration_id = calibration_id_;
    sync.slope = slope_;
    sync.intercept_s = *offset_;
    sync.wall_delta_s = wall_delta_;
    sync.calibrated_mono = valid.front().probe.h1;
    for (const Valid& v : valid) {
        sync.calibrated_mono = std::max(sync.calibrated_mono, v.probe.h1);
    }
    // Half the link delay, two ticks of the ring's 32768 Hz clock, fit residual.
    sync.uncertainty_us = (delay / 2.0 + 2.0 / 32768.0 + residual) * 1e6;
    sync.drift_ppm = drift;
    sync.probes.reserve(valid.size());
    for (std::size_t i = 0; i < valid.size(); ++i) {
        ClockProbe p = valid[i].probe;
        p.selected = (i == best);
        sync.probes.push_back(p);
    }
    calibration_ = sync;
    error_.clear();
    return sync;
}

void DeviceClock::observe(std::int64_t t_dev_us, double arrival_mono) {
    if (calibration_) {
        return;  // Arrival queueing must never pull an actively calibrated clock.
    }
    const double dev = static_cast<double>(t_dev_us) / 1e6;
    const double arrival = arrival_mono;
    if (!offset_) {
        offset_ = arrival - slope_ * dev;
    }
    // A sample cannot be acquired after its notification arrived. A slow first
    // connection event can bias the cold-start offset by hundreds of
    // milliseconds; enforce this upper bound at once, then slew ordinary
    // updates.
    offset_ = std::min(*offset_, arrival - slope_ * dev);
    if (!window_) {
        window_ = arrival;
    }
    const Point candidate{dev, arrival};
    if (!lowest_ || arrival - slope_ * dev < lowest_->host - slope_ * lowest_->dev) {
        lowest_ = candidate;
    }
    if (arrival - *window_ >= 2.0) {
        points_.push_back(*lowest_);
        if (points_.size() > max_points) {
            points_.pop_front();
        }
        if (points_.size() >= 3) {
            const double x0 = points_.front().dev;
            const double y0 = points_.front().host;
            double xsum = 0.0;
            double ysum = 0.0;
            for (const Point& p : points_) {
                xsum += p.dev - x0;
                ysum += p.host - y0;
            }
            const double n = static_cast<double>(points_.size());
            const double xm = xsum / n;
            const double ym = ysum / n;
            double den = 0.0;
            double num = 0.0;
            for (const Point& p : points_) {
                const double dx = (p.dev - x0) - xm;
                den += dx * dx;
                num += dx * ((p.host - y0) - ym);
            }
            if (den != 0.0) {
                double slope = num / den;
                slope = std::min(1.001, std::max(0.999, slope));
                const double updated = slope_ * 0.8 + slope * 0.2;
                // Pivot the line at the current device time so the mapping
                // does not jump when the slope changes.
                offset_ = *offset_ + (slope_ - updated) * dev;
                slope_ = updated;
            }
        }
        const double target = lowest_->host - slope_ * lowest_->dev;
        offset_ = *offset_ + std::max(-0.0005, std::min(0.0005, target - *offset_));
        window_ = arrival;
        lowest_ = candidate;
    }
}

double DeviceClock::map(std::int64_t t_dev_us) {
    if (!offset_) {
        observe(t_dev_us, monotonic_now());
    }
    double host = slope_ * static_cast<double>(t_dev_us) / 1e6 + *offset_ + wall_delta_;
    const double raw_host = host;
    if (last_dev_ && t_dev_us >= *last_dev_) {
        host = std::max(host, last_host_ + (t_dev_us > *last_dev_ ? 1e-6 : 0.0));
    }
    if (!last_dev_ || t_dev_us >= *last_dev_) {
        last_dev_ = t_dev_us;
        last_host_ = host;
        monotonic_correction_us_ = std::max(0.0, (host - raw_host) * 1e6);
    }
    return host;
}

}  // namespace synosdk
