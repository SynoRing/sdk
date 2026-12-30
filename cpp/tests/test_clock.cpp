// SPDX-License-Identifier: Apache-2.0
//
// Clock mapping. The scenarios and tolerances are those of the reference
// implementation's tests, so both ports are held to the same behaviour.
#include <cmath>
#include <vector>

#include "harness.hpp"
#include "synosdk/clock.hpp"

using namespace synosdk;

namespace {

// A probe taken at device time `x` seconds with the given link delay and
// device processing time, for a host clock `host = offset + slope * device`.
ClockProbe probe(double x = 1.0, double delay = 0.01, double process = 0.2, double slope = 1.0,
                 double offset = 100.0, std::uint64_t boot = 1) {
    ClockProbe p;
    p.d2 = static_cast<std::uint64_t>(std::llround(x * 1e6));
    p.d3 = static_cast<std::uint64_t>(std::llround((x + process) * 1e6));
    p.h0 = offset + slope * x - delay / 2;
    p.h1 = offset + slope * (x + process) + delay / 2;
    p.boot_id = boot;
    return p;
}

}  // namespace

TEST(clock, four_timestamps_remove_processing_and_choose_low_delay) {
    DeviceClock c(0.0);
    c.set_boot(1);
    const ClockSync result = c.calibrate({probe(1.0, 0.1), probe(1.0, 0.008)});
    CHECK_NEAR(result.rtt_us, 8000.0, 1e-3);
    CHECK_NEAR(c.offset().value(), 100.0, 1e-9);
    int selected = 0;
    for (const ClockProbe& p : result.probes) {
        selected += p.selected ? 1 : 0;
    }
    CHECK_EQ(result.probes.size(), 2u);
    CHECK_EQ(selected, 1);
    CHECK(result.probes[1].selected);
    CHECK_EQ(result.calibration_id, 1u);
    CHECK_EQ(result.boot_id, 1ull);
    CHECK(!result.drift_ppm.has_value());
    // Half the delay plus two ticks of the 32768 Hz device clock.
    CHECK_NEAR(result.uncertainty_us, 4000.0 + 2e6 / 32768.0, 1e-3);

    c.observe(2000000, 900.0);  // A slow packet must not move an active mapping.
    CHECK_NEAR(c.offset().value(), 100.0, 1e-9);
    CHECK_NEAR(c.map(2000000), 102.0, 1e-9);

    CHECK(c.snapshot(result.calibrated_mono + 1).quality == ClockQuality::Synced);
    CHECK(c.snapshot(result.calibrated_mono + 61).quality == ClockQuality::Stale);
    CHECK(c.snapshot(result.calibrated_mono + 1).uncertainty_us.value() > result.uncertainty_us);
    CHECK_NEAR(c.snapshot(result.calibrated_mono + 5).age_s.value(), 5.0, 1e-9);
}

TEST(clock, drift_boot_and_invalid_probes) {
    DeviceClock c(0.0);
    c.set_boot(1);
    ClockSync result;
    for (double x : {1.0, 31.0, 61.0, 91.0}) {
        result = c.calibrate({probe(x, 0.01, 0.2, 1.00004)});
    }
    CHECK(result.drift_ppm.has_value());
    CHECK_NEAR(*result.drift_ppm, 40.0, 0.001);
    CHECK_NEAR(c.offset().value(), 100.0, 1e-6);
    CHECK_EQ(result.calibration_id, 4u);

    ClockProbe backwards = probe();
    backwards.d3 = 0;  // T3 before T2
    CHECK_THROWS(c.calibrate({backwards}), InvalidArgument);
    CHECK_THROWS(c.calibrate({probe(1.0, 0.01, 0.2, 1.0, 100.0, 99)}), InvalidArgument);  // other boot
    CHECK_THROWS(c.calibrate({probe(1.0, 2.5)}), InvalidArgument);  // implausible delay
    CHECK_THROWS(c.calibrate({}), InvalidArgument);

    CHECK(c.set_boot(2));
    CHECK(!c.calibration().has_value());
    CHECK_EQ(c.slope(), 1.0);
    CHECK(!c.offset().has_value());
    CHECK(!c.set_boot(1));      // retired
    CHECK(c.set_boot(2));       // current
    CHECK(c.set_boot(0));       // unknown changes nothing
    CHECK_EQ(c.boot_id(), 2ull);
}

TEST(clock, calibration_bursts_do_not_overweight_the_drift_fit) {
    DeviceClock c(0.0);
    c.set_boot(1);
    // Many calibrations within ten seconds are one drift point, so no fit yet
    // even though more than three calibrations exist.
    ClockSync result;
    for (double x : {1.0, 2.0, 3.0, 4.0, 5.0}) {
        result = c.calibrate({probe(x, 0.01, 0.2, 1.0005)});
    }
    CHECK(!result.drift_ppm.has_value());
    CHECK_EQ(c.slope(), 1.0);
    // A drift far outside +-1000 ppm is clamped.
    DeviceClock wild(0.0);
    wild.set_boot(1);
    for (double x : {1.0, 31.0, 61.0, 91.0}) {
        result = wild.calibrate({probe(x, 0.01, 0.2, 1.01)});
    }
    CHECK_NEAR(wild.slope(), 1.001, 1e-12);
    CHECK_NEAR(*result.drift_ppm, 1000.0, 1e-6);
}

TEST(clock, passive_mapping_is_monotonic_and_learns_drift) {
    DeviceClock c(0.0);
    std::vector<double> mapped;
    for (int i = 0; i < 10000; ++i) {
        const std::int64_t dev = static_cast<std::int64_t>(i) * 10000;
        const double arrival = 100 + static_cast<double>(dev) / 1e6 * 1.00004 + (i % 31) * 0.0001;
        c.observe(dev, arrival);
        mapped.push_back(c.map(dev));
    }
    for (std::size_t i = 1; i < mapped.size(); ++i) {
        CHECK(mapped[i] > mapped[i - 1]);
    }
    CHECK(std::fabs(c.slope() - 1.00004) < 0.000015);
    const double learned = c.slope();
    c.reset();
    CHECK_EQ(c.slope(), learned);  // reset keeps the drift estimate
    CHECK(!c.offset().has_value());
}

TEST(clock, passive_mapping_recovers_from_a_delayed_first_packet) {
    DeviceClock c(1000.0);
    double previous = 0.0;
    const std::pair<std::int64_t, double> packets[] = {
        {1000000, 100.6}, {1500000, 100.61}, {2000000, 101.01}};
    for (const auto& packet : packets) {
        c.observe(packet.first, packet.second);
        const double mapped = c.map(packet.first);
        // A sample cannot have been taken after its notification arrived.
        CHECK(previous < mapped);
        CHECK(mapped <= packet.second + c.wall_delta() + 1e-6);
        previous = mapped;
    }
}

TEST(clock, map_never_goes_backwards_for_ordered_samples) {
    DeviceClock c(0.0);
    c.observe(1000000, 50.0);
    const double a = c.map(1000000);
    // A much earlier arrival pulls the offset down by more than the sample
    // spacing; the mapping must still advance, by at least a microsecond.
    c.observe(1001000, 49.0);
    const double b = c.map(1001000);
    CHECK(b > a);
    CHECK_NEAR(b - a, 1e-6, 1e-9);
    CHECK(c.snapshot(0.0).monotonic_correction_us > 0.0);
    CHECK_EQ(c.map(1001000), b);  // same device time, same host time
    // Out-of-order (older) samples map through the raw model.
    CHECK(c.map(500000) < a);
}

TEST(clock, snapshot_reports_quality) {
    DeviceClock c(0.0);
    ClockState s = c.snapshot(10.0);
    CHECK(s.quality == ClockQuality::Unsynced);
    CHECK(!s.age_s.has_value());
    CHECK(!s.uncertainty_us.has_value());
    CHECK(!s.calibration.has_value());
    c.set_syncing(true);
    CHECK(c.snapshot(10.0).quality == ClockQuality::Syncing);
    c.set_syncing(false);
    c.set_error("probe timed out");
    CHECK_EQ(c.snapshot(10.0).error, std::string("probe timed out"));
    c.set_boot(7);  // a new boot clears the error
    CHECK(c.snapshot(10.0).error.empty());
    CHECK_EQ(c.snapshot(10.0).boot_id, 7ull);
    c.calibrate({probe(1.0, 0.01, 0.2, 1.0, 100.0, 7)});
    s = c.snapshot(0.0);  // "now" before the calibration: age clamps to zero
    CHECK_EQ(s.age_s.value(), 0.0);
    CHECK(s.quality == ClockQuality::Synced);
    CHECK(s.calibration.has_value());
}
