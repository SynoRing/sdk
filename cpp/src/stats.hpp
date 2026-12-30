// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <utility>
#include <vector>

#include "synosdk/types.hpp"

namespace synosdk {
namespace detail {

/// Loss, rate and latency accounting of one IMU stream. Not thread-safe.
class Statistics {
public:
    /// `arrival_wall` is the batch's arrival on the host wall clock and
    /// `now_mono` the host monotonic time, both in seconds.
    void add(const ImuBatch& batch, double arrival_wall, double now_mono) {
        if (batch.stream_boundary) {
            ++boundaries_;
        } else if (seq_) {
            // Sequence numbers wrap; a jump backwards (a reordered or repeated
            // batch) is not counted as loss.
            const std::uint32_t delta = batch.seq - *seq_ - 1u;
            if (delta < 0x80000000u) {
                drops_ += delta;
            }
        }
        seq_ = batch.seq;
        times_.emplace_back(now_mono, batch.samples.size());
        if (times_.size() > max_times) {
            times_.pop_front();
        }
        for (const ImuSample& s : batch.samples) {
            latencies_.push_back((arrival_wall - s.t_host) * 1000.0);
            if (latencies_.size() > max_latencies) {
                latencies_.pop_front();
            }
        }
    }

    StreamStats snapshot(std::uint64_t overflow) const {
        std::vector<double> values(latencies_.begin(), latencies_.end());
        std::sort(values.begin(), values.end());
        const auto pct = [&values](double p) {
            if (values.empty()) {
                return 0.0;
            }
            const double index = std::nearbyint(static_cast<double>(values.size() - 1) * p);
            return values[static_cast<std::size_t>(index)];
        };
        StreamStats stats;
        if (times_.size() > 1) {
            const double span = times_.back().first - times_.front().first;
            std::size_t samples = 0;
            for (std::size_t i = 1; i < times_.size(); ++i) {
                samples += times_[i].second;
            }
            stats.rate_hz = span > 0.0 ? static_cast<double>(samples) / span : 0.0;
        }
        stats.drops = drops_;
        stats.queue_overflow = overflow;
        stats.boundaries = boundaries_;
        stats.latency_ms = {pct(0.5), pct(0.9), pct(0.99)};
        return stats;
    }

private:
    static constexpr std::size_t max_times = 1024;
    static constexpr std::size_t max_latencies = 4096;

    std::optional<std::uint32_t> seq_;
    std::uint64_t drops_ = 0;
    std::uint64_t boundaries_ = 0;
    std::deque<std::pair<double, std::size_t>> times_;
    std::deque<double> latencies_;
};

}  // namespace detail
}  // namespace synosdk
