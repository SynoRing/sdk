// SPDX-License-Identifier: Apache-2.0
//
// Session behaviour against a scripted ring: handshake, command/ack matching,
// timeouts, streams, callbacks, reconnection, identity checks, clock, power.
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <thread>
#include <type_traits>
#include <vector>

#include "harness.hpp"
#include "mock_transport.hpp"
#include "synosdk/synosdk.hpp"

using namespace synosdk;
using namespace std::chrono_literals;
using harness::wait_until;
using mock::MockTransport;

// The confirmation tag cannot be produced by accident.
static_assert(!std::is_convertible<bool, ConfirmDeviceOff>::value, "bool must not confirm");
static_assert(!std::is_constructible<ConfirmDeviceOff, bool>::value, "bool must not confirm");
static_assert(!std::is_convertible<int, ConfirmDeviceOff>::value, "int must not confirm");

namespace {

ConnectOptions options_for(const std::shared_ptr<MockTransport>& transport) {
    ConnectOptions o;
    o.transport = transport;
    o.timeout = 2000ms;
    o.command_timeout = 300ms;
    o.auto_clock_sync = false;
    o.reconnect.initial_backoff_s = 0.005;
    o.reconnect.max_backoff_s = 0.02;
    return o;
}

/// Thread-safe record of connection events.
struct Events {
    void attach(Ring& ring) {
        ring.on_connection([this](const ConnectionEvent& e) {
            std::lock_guard<std::mutex> lock(mutex);
            events.push_back(e);
        });
    }
    std::size_t count(ConnectionEvent::Kind kind) const {
        std::lock_guard<std::mutex> lock(mutex);
        std::size_t n = 0;
        for (const auto& e : events) {
            n += e.kind == kind ? 1 : 0;
        }
        return n;
    }
    ConnectionEvent last(ConnectionEvent::Kind kind) const {
        std::lock_guard<std::mutex> lock(mutex);
        ConnectionEvent found;
        for (const auto& e : events) {
            if (e.kind == kind) {
                found = e;
            }
        }
        return found;
    }
    mutable std::mutex mutex;
    std::vector<ConnectionEvent> events;
};

mock::RawSample one_g() {
    mock::RawSample s;
    s.az = 8197;  // 1 g at 4 g full scale
    s.gx = 100;   // 7 dps at 2000 dps full scale
    return s;
}

std::vector<std::string> names(std::initializer_list<const char*> list) {
    return std::vector<std::string>(list.begin(), list.end());
}

}  // namespace

// --- handshake -------------------------------------------------------------

TEST(session, handshake_reads_identity_and_subscribes) {
    auto t = std::make_shared<MockTransport>();
    Ring ring = Ring::connect(options_for(t));
    CHECK(ring.is_connected());
    const DeviceInfo info = ring.info();
    CHECK_EQ(info.serial, std::string("0123456789abcdef"));
    CHECK_EQ(info.proto_version, 101u);
    CHECK_EQ(info.address, std::string("AA:BB:CC:DD:EE:01"));
    CHECK(info.capabilities.orientation);
    CHECK(!info.capabilities.qvar);
    CHECK_EQ(ring.cached_status().boot_id, 0x1111ull);
    CHECK_EQ(ring.status().fw_version, std::string("0.1.0"));
    CHECK_EQ(ring.clock().boot_id, 0x1111ull);
    CHECK(ring.clock().quality == ClockQuality::Unsynced);
    // Events and status always; sensor channels only on demand.
    CHECK(t->subscribed(Channel::Event));
    CHECK(t->subscribed(Channel::Status));
    CHECK(!t->subscribed(Channel::Imu));
    CHECK(!t->subscribed(Channel::Touch));
    CHECK(t->commands().empty());  // The handshake itself sends no command.
    CHECK_EQ(ring.link().mtu.value_or(0), 247u);
    ring.close();
    CHECK(!ring.is_connected());
    CHECK(!t->connected());
    ring.close();  // idempotent
    CHECK_THROWS(ring.status(), Disconnected);
}

TEST(session, protocol_version_constants_and_format) {
    // Wire value = major * 10000 + minor * 100 + patch.
    CHECK_EQ(format_protocol_version(100), std::string("0.1.0"));
    CHECK_EQ(format_protocol_version(102), std::string("0.1.2"));
    CHECK_EQ(format_protocol_version(199), std::string("0.1.99"));
    CHECK_EQ(format_protocol_version(200), std::string("0.2.0"));
    CHECK_EQ(format_protocol_version(3), std::string("0.0.3"));
    CHECK_EQ(format_protocol_version(0), std::string("0.0.0"));
    CHECK_EQ(format_protocol_version(10000), std::string("1.0.0"));
    CHECK_EQ(format_protocol_version(10203), std::string("1.2.3"));
    CHECK_EQ(format_protocol_version(4294967295u), std::string("429496.72.95"));
    // Built for 0.1.0; accepts every 0.1.x.
    CHECK_EQ(std::string(protocol_version), std::string("0.1.1"));
    CHECK_EQ(format_protocol_version(protocol_version_number), std::string(protocol_version));
    CHECK_EQ(protocol_version_number, 101u);
    CHECK_EQ(protocol_version_min, 100u);
    CHECK_EQ(protocol_version_max, 199u);
}

TEST(session, compatible_protocol_versions_are_accepted) {
    // Any 0.1.x ring works with an SDK built for 0.1.0.
    for (std::uint32_t wire : {100u, 101u, 150u, 199u}) {
        auto t = std::make_shared<MockTransport>();
        t->edit_device([wire](mock::Device& d) { d.proto_version = wire; });
        Ring ring = Ring::connect(options_for(t));
        CHECK(ring.is_connected());
        CHECK_EQ(ring.info().proto_version, wire);
    }
}

TEST(session, protocol_mismatch_names_the_side_to_upgrade) {
    struct Case {
        std::uint32_t wire;
        ProtocolMismatch::Upgrade upgrade;
        const char* message;
    };
    const Case cases[] = {
        // Older, non-public firmware reports 2 or 3 (0.0.2 / 0.0.3).
        {2, ProtocolMismatch::Upgrade::Firmware,
         "Protocol mismatch: the ring speaks protocol 0.0.2, this SDK supports 0.1.x: "
         "update the firmware."},
        {3, ProtocolMismatch::Upgrade::Firmware,
         "Protocol mismatch: the ring speaks protocol 0.0.3, this SDK supports 0.1.x: "
         "update the firmware."},
        {0, ProtocolMismatch::Upgrade::Firmware,
         "Protocol mismatch: the ring speaks protocol 0.0.0, this SDK supports 0.1.x: "
         "update the firmware."},
        {99, ProtocolMismatch::Upgrade::Firmware,
         "Protocol mismatch: the ring speaks protocol 0.0.99, this SDK supports 0.1.x: "
         "update the firmware."},
        {200, ProtocolMismatch::Upgrade::Sdk,
         "Protocol mismatch: the ring speaks protocol 0.2.0, this SDK supports 0.1.x: "
         "update the SDK."},
        {10000, ProtocolMismatch::Upgrade::Sdk,
         "Protocol mismatch: the ring speaks protocol 1.0.0, this SDK supports 0.1.x: "
         "update the SDK."},
    };
    for (const Case& c : cases) {
        auto t = std::make_shared<MockTransport>();
        t->edit_device([&c](mock::Device& d) { d.proto_version = c.wire; });
        try {
            Ring::connect(options_for(t));
            CHECK(false);
        } catch (const ProtocolMismatch& e) {
            CHECK_EQ(e.device(), c.wire);
            CHECK_EQ(e.sdk_min(), 100u);
            CHECK_EQ(e.sdk_max(), 199u);
            CHECK(e.upgrade() == c.upgrade);
            CHECK_EQ(std::string(e.what()), std::string(c.message));
        }
        CHECK(!t->connected());  // The failed attempt released the link.
        CHECK(t->commands().empty());
    }

    // The range is shown as a series only when it is exactly one.
    CHECK_EQ(std::string(ProtocolMismatch(102, 102, 200).what()),
             std::string("Protocol mismatch: the ring speaks protocol 0.2.0, this SDK supports "
                         "0.1.2: update the SDK."));
    CHECK_EQ(std::string(ProtocolMismatch(100, 299, 3).what()),
             std::string("Protocol mismatch: the ring speaks protocol 0.0.3, this SDK supports "
                         "0.1.0 to 0.2.99: update the firmware."));
}

TEST(session, selects_ring_by_signal_or_serial) {
    mock::Device far;
    far.address = "AA:00:00:00:00:01";
    far.serial = "aaaaaaaaaaaaaaaa";
    far.rssi_dbm = -80;
    mock::Device near;
    near.address = "AA:00:00:00:00:02";
    near.serial = "bbbbbbbbbbbbbbbb";
    near.rssi_dbm = -40;

    // No selection: the strongest signal wins, whatever the scan order.
    {
        auto t = std::make_shared<MockTransport>();
        t->set_devices({far, near});
        Ring ring = Ring::connect(options_for(t));
        CHECK_EQ(ring.info().serial, near.serial);
        CHECK_EQ(t->connect_count(), 1);
    }
    // By serial: confirmed from INFO, so the nearer ring is tried and released.
    {
        auto t = std::make_shared<MockTransport>();
        t->set_devices({far, near});
        ConnectOptions o = options_for(t);
        o.serial = far.serial;
        Ring ring = Ring::connect(o);
        CHECK_EQ(ring.info().serial, far.serial);
        CHECK_EQ(ring.info().address, far.address);
        CHECK_EQ(t->connect_count(), 2);
    }
    // By address: no scan at all.
    {
        auto t = std::make_shared<MockTransport>();
        t->set_devices({far, near});
        ConnectOptions o = options_for(t);
        o.address = far.address;
        Ring ring = Ring::connect(o);
        CHECK_EQ(ring.info().serial, far.serial);
        CHECK_EQ(t->scan_count(), 0);
    }
    // Address and serial that disagree.
    {
        auto t = std::make_shared<MockTransport>();
        t->set_devices({far, near});
        ConnectOptions o = options_for(t);
        o.address = far.address;
        o.serial = near.serial;
        CHECK_THROWS(Ring::connect(o), IdentityChanged);
        CHECK(!t->connected());
    }
}

TEST(session, not_found) {
    auto t = std::make_shared<MockTransport>();
    t->set_devices({});
    ConnectOptions o = options_for(t);
    o.timeout = 100ms;
    CHECK_THROWS(Ring::connect(o), NotFound);

    // A serial nobody in range has: every ring is tried once, then NotFound.
    t->set_devices({mock::Device{}});
    o.serial = "ffffffffffffffff";
    CHECK_THROWS(Ring::connect(o), NotFound);
    CHECK_EQ(t->connect_count(), 1);
    CHECK(!t->connected());

    CHECK_EQ(Ring::scan(50ms, t).size(), 1u);
}

// --- commands ---------------------------------------------------------------

TEST(session, commands_match_acks_by_req_id) {
    auto t = std::make_shared<MockTransport>();
    Ring ring = Ring::connect(options_for(t));
    // Stray acknowledgements (a late one from before, an unknown id) are ignored.
    CHECK(t->notify(Channel::Event, mock::ack_payload(4000, AckStatus::Invalid, "stale")));
    CHECK(t->notify(Channel::Event, mock::ack_payload(999)));
    ring.set_name("Ring-A");
    ring.start_stream();
    ring.stop_stream();
    CHECK_EQ(ring.info().name, std::string("Ring-A"));
    const auto commands = t->decoded_commands();
    CHECK_EQ(commands.size(), 3u);
    CHECK_EQ(commands[0].req_id, 1u);
    CHECK_EQ(commands[1].req_id, 2u);
    CHECK_EQ(commands[2].req_id, 3u);
    CHECK_EQ(std::get<codec::SetDeviceName>(commands[0].command).name, std::string("Ring-A"));
    CHECK(t->commands() == names({"set_device_name", "start_stream", "stop_stream"}));

    // Concurrent callers each get their own acknowledgement.
    std::atomic<int> ok{0};
    std::vector<std::thread> threads;
    for (int i = 0; i < 8; ++i) {
        threads.emplace_back([&] {
            for (int k = 0; k < 20; ++k) {
                ring.start_stream();
                ++ok;
            }
        });
    }
    for (auto& th : threads) {
        th.join();
    }
    CHECK_EQ(ok.load(), 160);
    CHECK_EQ(t->count("start_stream"), 161u);
}

TEST(session, command_error_carries_status_and_detail) {
    auto t = std::make_shared<MockTransport>();
    Ring ring = Ring::connect(options_for(t));
    t->reject("set_device_name", AckStatus::Range, "name too long");
    try {
        ring.set_name("Ring-B");
        CHECK(false);
    } catch (const CommandError& e) {
        CHECK(e.status() == AckStatus::Range);
        CHECK_EQ(e.detail(), std::string("name too long"));
        CHECK(std::string(e.what()).find("ACK_ERR_RANGE") != std::string::npos);
    }
    CHECK_EQ(ring.info().name, std::string("SynoRing_cdef"));  // unchanged on failure
    t->accept("set_device_name");
    ring.set_name("Ring-B");
    CHECK_EQ(ring.info().name, std::string("Ring-B"));
}

TEST(session, command_timeout_then_recovery) {
    auto t = std::make_shared<MockTransport>();
    Ring ring = Ring::connect(options_for(t));
    t->ignore("start_stream");
    const auto start = std::chrono::steady_clock::now();
    try {
        ring.start_stream();
        CHECK(false);
    } catch (const Timeout& e) {
        CHECK(std::string(e.what()).find("start_stream req_id=1") != std::string::npos);
    }
    const auto elapsed = std::chrono::steady_clock::now() - start;
    CHECK(elapsed >= 280ms);
    CHECK(elapsed < 2s);
    // The session is still usable, and the late ack of the timed-out command
    // does not satisfy the next one.
    t->accept("start_stream");
    CHECK(t->notify(Channel::Event, mock::ack_payload(1)));
    ring.stop_stream();
    CHECK(ring.is_connected());
    CHECK_EQ(t->decoded_commands().back().req_id, 2u);
}

TEST(session, slow_links_get_longer_timeouts) {
    auto t = std::make_shared<MockTransport>();
    Ring ring = Ring::connect(options_for(t));
    CHECK_EQ(ring.link_timeout(2.0), 2.0);  // link parameters unknown: the floor
    // IDLE as the firmware negotiates it: 397.5 ms interval (318 units), latency 4.
    t->set_ci_actual(318);
    t->set_latency_actual(4);
    const LinkParams link = ring.set_profile(Profile::Idle);
    CHECK_NEAR(link.conn_interval_ms, 397.5, 1e-9);
    CHECK_EQ(link.latency, 4u);
    // (latency + 3) connection events plus half a second.
    CHECK_NEAR(ring.link_timeout(2.0), 7 * 0.3975 + 0.5, 1e-9);
    CHECK_NEAR(ring.link_timeout(10.0), 10.0, 1e-12);
    // A fast link falls back to the floor.
    t->set_ci_actual(6);
    t->set_latency_actual(0);
    ring.set_profile(Profile::Realtime);
    CHECK_NEAR(ring.link_timeout(2.0), 2.0, 1e-12);
}

TEST(session, set_profile_waits_for_the_negotiated_link) {
    for (bool before : {true, false}) {
        auto t = std::make_shared<MockTransport>();
        t->reply_before_ack(before);
        t->set_ci_actual(12);
        Ring ring = Ring::connect(options_for(t));
        const LinkParams link = ring.set_profile(Profile::Record);
        CHECK_NEAR(link.conn_interval_ms, 15.0, 1e-12);
        CHECK_EQ(link.phy, 2u);
        CHECK(ring.cached_status().profile == Profile::Record);
        CHECK_NEAR(ring.cached_status().link.conn_interval_ms, 15.0, 1e-12);

        CustomProfile custom;
        custom.ci_min = 24;
        custom.ci_max = 40;
        ring.set_profile(custom);
        const auto sent = std::get<codec::SetStreamProfile>(t->decoded_commands().back().command);
        CHECK(sent.profile == Profile::Custom);
        CHECK(sent.custom.has_value());
        CHECK_EQ(sent.custom->ci_max, 40u);
    }
}

TEST(session, arguments_are_validated_before_anything_is_sent) {
    auto t = std::make_shared<MockTransport>();
    Ring ring = Ring::connect(options_for(t));
    ImuConfig config;
    config.odr_hz = 333;
    CHECK_THROWS(ring.set_imu_config(config), InvalidArgument);
    config = ImuConfig{};
    config.batch_size = 13;
    CHECK_THROWS(ring.set_imu_config(config), InvalidArgument);
    config = ImuConfig{};
    config.gyro_fs_dps = 125;
    CHECK_THROWS(ring.set_imu_config(config), InvalidArgument);
    CustomProfile custom;
    custom.ci_min = 5;
    CHECK_THROWS(ring.set_profile(custom), InvalidArgument);
    custom = CustomProfile{};
    custom.ci_max = 3200;
    custom.latency = 10;  // supervision budget exceeded
    CHECK_THROWS(ring.set_profile(custom), InvalidArgument);
    CHECK_THROWS(ring.set_profile(Profile::Custom), InvalidArgument);
    CHECK_THROWS(ring.set_name(""), InvalidArgument);
    CHECK_THROWS(ring.set_name(std::string(27, 'x')), InvalidArgument);
    CHECK_THROWS(ring.set_name("tab\there"), InvalidArgument);
    CHECK_THROWS(ring.set_name("bad\xff"), InvalidArgument);
    TouchConfig touch;
    touch.hold_threshold = 200;  // above enter_threshold
    CHECK_THROWS(ring.set_touch_config(touch), InvalidArgument);
    PowerPolicy policy;
    policy.wake_on_touch = false;
    policy.wake_on_motion = false;
    CHECK_THROWS(ring.set_power_policy(policy), InvalidArgument);
    CHECK(t->commands().empty());

    // Valid values go through.
    ring.set_name(std::string("\xe6\x88\x92\xe6\x8c\x87"));  // 6 bytes of UTF-8
    ring.set_power_policy(PowerPolicy{});
    TouchConfig tuned;
    tuned.enter_threshold = 200;
    // The request carries no per-electrode lists; the readback has the ring's.
    TouchConfig read_back = tuned;
    read_back.electrode_sensitivity_offset.assign(6, 0);
    read_back.electrode_gain_pct.assign(6, 100);
    CHECK(ring.set_touch_config(tuned) == read_back);
    CHECK(t->commands() == names({"set_device_name", "set_power_policy", "set_touch_config"}));
}

// --- touch tuning -----------------------------------------------------------

TEST(session, per_electrode_touch_tuning_round_trip) {
    auto t = std::make_shared<MockTransport>();
    Ring ring = Ring::connect(options_for(t));
    std::atomic<int> notified{0};
    ring.on_status([&](const DeviceStatus&) { ++notified; });

    TouchConfig plain;
    plain.enter_threshold = 75;
    plain.hold_threshold = 55;
    plain.noise_floor = 25;
    plain.release_ms = 60;
    plain.sensitivity = 1;
    TouchConfig tuned = plain;
    tuned.electrode_sensitivity_offset = {-1, 0, 1, 0, 0, 2};
    tuned.electrode_gain_pct = {222, 100, 100, 100, 100, 25};
    CHECK(ring.set_touch_config(tuned) == tuned);
    CHECK_EQ(notified.load(), 1);
    const TouchConfig sent =
        std::get<codec::SetTouchConfig>(t->decoded_commands().back().command).config;
    CHECK(sent == tuned);
    CHECK(*ring.status().touch_config == tuned);

    // Thresholds alone: both lists survive and nothing is sent for them.
    TouchConfig thresholds = plain;
    thresholds.enter_threshold = 90;
    TouchConfig expected = tuned;
    expected.enter_threshold = 90;
    CHECK(ring.set_touch_config(thresholds) == expected);
    CHECK(std::get<codec::SetTouchConfig>(t->decoded_commands().back().command).config ==
          thresholds);

    // Only one list given: the other is kept.
    TouchConfig gains = plain;
    gains.electrode_gain_pct.assign(6, 100);
    expected = tuned;
    expected.electrode_gain_pct.assign(6, 100);
    CHECK(ring.set_touch_config(gains) == expected);

    // The ring rejects a base level that pushes a kept offset out of 0..3.
    TouchConfig shifted = plain;
    shifted.sensitivity = 2;
    try {
        ring.set_touch_config(shifted);
        CHECK(false);
    } catch (const CommandError& e) {
        CHECK(e.status() == AckStatus::Range);
    }
    CHECK_EQ(ring.status().touch_config->sensitivity, 1u);
}

TEST(session, per_electrode_touch_tuning_is_validated_before_sending) {
    auto t = std::make_shared<MockTransport>();
    Ring ring = Ring::connect(options_for(t));
    const auto rejected = [&](const TouchConfig& config) {
        CHECK_THROWS(ring.set_touch_config(config), InvalidArgument);
    };
    TouchConfig config;  // sensitivity 3
    config.electrode_gain_pct.assign(5, 100);
    rejected(config);
    config.electrode_gain_pct.assign(7, 100);
    rejected(config);
    config.electrode_gain_pct = {100, 100, 100, 100, 100, 24};
    rejected(config);
    config.electrode_gain_pct = {100, 100, 100, 100, 100, 401};
    rejected(config);
    config = TouchConfig{};
    config.electrode_sensitivity_offset.assign(5, 0);
    rejected(config);
    config.electrode_sensitivity_offset.assign(7, 0);
    rejected(config);
    config.electrode_sensitivity_offset = {0, 0, 0, 0, 0, 1};  // 3 + 1
    rejected(config);
    config.electrode_sensitivity_offset = {-4, 0, 0, 0, 0, 0};
    rejected(config);
    CHECK(t->commands().empty());

    // The limits themselves are accepted.
    config.electrode_sensitivity_offset = {-3, 0, 0, 0, 0, 0};
    config.electrode_gain_pct = {25, 400, 100, 100, 100, 100};
    CHECK(ring.set_touch_config(config) == config);
}

TEST(session, per_electrode_touch_tuning_needs_protocol_0_1_1) {
    auto t = std::make_shared<MockTransport>();
    t->edit_device([](mock::Device& d) { d.proto_version = 100; });
    Ring ring = Ring::connect(options_for(t));
    TouchConfig gains;
    gains.electrode_gain_pct.assign(6, 100);
    TouchConfig offsets;
    offsets.electrode_sensitivity_offset.assign(6, 0);
    CHECK_THROWS(ring.set_touch_config(gains), Unsupported);
    CHECK_THROWS(ring.set_touch_config(offsets), Unsupported);
    try {
        ring.set_touch_config(gains);
        CHECK(false);
    } catch (const Unsupported& e) {
        CHECK(std::string(e.what()).find("0.1.1 or later (this one speaks 0.1.0)") !=
              std::string::npos);
    }
    CHECK(t->commands().empty());  // nothing was sent

    // The five scalar settings work as before and read back without lists.
    TouchConfig plain;
    plain.sensitivity = 1;
    const TouchConfig back = ring.set_touch_config(plain);
    CHECK(back == plain);
    CHECK(back.electrode_gain_pct.empty());
    CHECK(back.electrode_sensitivity_offset.empty());
}

TEST(session, recalibrate_touch_keeps_settings_and_reports_errors) {
    auto t = std::make_shared<MockTransport>();
    Ring ring = Ring::connect(options_for(t));
    TouchConfig config;
    config.sensitivity = 0;
    config.electrode_gain_pct = {222, 100, 100, 100, 100, 100};
    const TouchConfig applied = ring.set_touch_config(config);
    std::atomic<int> notified{0};
    ring.on_status([&](const DeviceStatus&) { ++notified; });
    CHECK(ring.recalibrate_touch() == applied);
    CHECK_EQ(notified.load(), 1);
    CHECK(t->commands() == names({"set_touch_config", "recalibrate_touch"}));
    CHECK(std::holds_alternative<codec::RecalibrateTouch>(t->decoded_commands().back().command));
    CHECK(*ring.status().touch_config == applied);

    t->reject("recalibrate_touch", AckStatus::Busy, "touch busy");
    try {
        ring.recalibrate_touch();
        CHECK(false);
    } catch (const CommandError& e) {
        CHECK(e.status() == AckStatus::Busy);
        CHECK_EQ(e.detail(), std::string("touch busy"));
    }
}

TEST(session, recalibrate_touch_on_a_ring_without_the_command) {
    auto t = std::make_shared<MockTransport>();
    t->edit_device([](mock::Device& d) { d.proto_version = 100; });
    t->set_touch_config(TouchConfig{});
    Ring ring = Ring::connect(options_for(t));
    try {
        ring.recalibrate_touch();
        CHECK(false);
    } catch (const CommandError& e) {
        CHECK(e.status() == AckStatus::Unsupported);
    }
}

// --- IMU stream -------------------------------------------------------------

TEST(session, stream_lifecycle) {
    auto t = std::make_shared<MockTransport>();
    Ring ring = Ring::connect(options_for(t));
    {
        ImuStream imu = ring.stream_imu();
        CHECK(imu.active());
        CHECK(t->streaming());
        CHECK(t->subscribed(Channel::Imu));
        CHECK(t->commands() == names({"set_stream_profile", "set_imu_config", "start_stream"}));
        const auto sent = t->decoded_commands();
        CHECK(std::get<codec::SetStreamProfile>(sent[0].command).profile == Profile::Realtime);
        const ImuConfig config = std::get<codec::SetImuConfig>(sent[1].command).config;
        CHECK_EQ(config.odr_hz, 240u);
        CHECK_EQ(config.batch_size, 2u);
        CHECK(!config.orientation);
        CHECK(imu.config() == config);
        CHECK(!imu.latest().has_value());

        std::atomic<int> batches{0};
        std::atomic<int> samples{0};
        imu.on_batch([&](const ImuBatch&) { ++batches; });
        imu.on_sample([&](const ImuSample&) { ++samples; });

        const std::uint64_t t0 = 5000000;
        CHECK(t->notify(Channel::Imu,
                        mock::imu_payload(0, t0, {one_g(), one_g()}, 0x1111, true)));
        ImuBatch batch;
        CHECK(imu.pop(batch, 2s));
        CHECK_EQ(batch.seq, 0u);
        CHECK(batch.stream_boundary);
        CHECK_EQ(batch.samples.size(), 2u);
        CHECK_NEAR(batch.samples[0].accel_g.z, 1.0, 0.001);
        CHECK_NEAR(batch.samples[0].gyro_dps.x, 7.0, 1e-9);
        CHECK_EQ(batch.samples[1].t_dev_us, t0 + 4167);
        // Two time axes: device microseconds and host wall clock.
        CHECK_NEAR(batch.samples[1].t_host, wall_now(), 1.0);
        CHECK(batch.samples[1].t_host > batch.samples[0].t_host);
        CHECK(batch.t_arrival_mono.has_value());
        CHECK_EQ(batch.boot_id, 0x1111ull);
        CHECK(!batch.samples[0].orientation.has_value());
        CHECK(!batch.samples[0].qvar_mv.has_value());

        CHECK(wait_until([&] { return samples.load() == 2; }));
        CHECK_EQ(batches.load(), 1);
        const auto latest = imu.latest();
        CHECK(latest.has_value());
        CHECK_EQ(latest->t_dev_us, t0 + 4167);
        CHECK(!imu.pop(batch, 10ms));  // drained; latest() is unaffected
        CHECK(imu.latest().has_value());

        // Batches 1 and 2 never arrive.
        CHECK(t->notify(Channel::Imu,
                        mock::imu_payload(3, t0 + 25000, {one_g(), one_g()}, 0x1111)));
        CHECK(imu.pop(batch, 2s));
        const StreamStats stats = imu.stats();
        CHECK_EQ(stats.drops, 2ull);
        CHECK_EQ(stats.boundaries, 1ull);
        CHECK_EQ(stats.queue_overflow, 0ull);

        imu.stop();
        CHECK(!imu.active());
        imu.stop();  // idempotent
        CHECK(!imu.pop(batch, 10ms));
    }
    CHECK(t->commands() == names({"set_stream_profile", "set_imu_config", "start_stream",
                                  "stop_stream", "set_stream_profile"}));
    CHECK(std::get<codec::SetStreamProfile>(t->decoded_commands().back().command).profile ==
          Profile::Idle);
    CHECK(!t->streaming());
    CHECK(!t->subscribed(Channel::Imu));
    CHECK(ring.is_connected());
}

TEST(session, stream_destructor_stops_the_ring) {
    auto t = std::make_shared<MockTransport>();
    Ring ring = Ring::connect(options_for(t));
    {
        StreamOptions o;
        o.profile = Profile::Record;
        o.idle_on_exit = false;
        ImuStream imu = ring.stream_imu(o);
        CHECK(t->streaming());
        // Record defaults to the largest batch.
        CHECK_EQ(imu.config().batch_size, 12u);
        ImuStream moved = std::move(imu);
        CHECK(moved.active());
        CHECK(t->streaming());  // moving a handle does not stop the stream
    }
    CHECK(!t->streaming());
    // idle_on_exit = false keeps the subscription and the link profile.
    CHECK(t->subscribed(Channel::Imu));
    CHECK_EQ(t->commands().back(), std::string("stop_stream"));
    // A new stream can follow.
    ImuStream again = ring.stream_imu();
    CHECK(t->streaming());
    // Closing the ring ends the stream as well.
    ring.close();
    CHECK(!again.active());
    CHECK_EQ(t->count("stop_stream"), 2u);
    ImuBatch batch;
    CHECK(!again.pop(batch, 10ms));
}

TEST(session, stream_start_failure_releases_the_slot) {
    auto t = std::make_shared<MockTransport>();
    Ring ring = Ring::connect(options_for(t));
    t->reject("start_stream", AckStatus::Busy, "ota in progress");
    CHECK_THROWS(ring.stream_imu(), CommandError);
    CHECK(!t->subscribed(Channel::Imu));
    t->accept("start_stream");
    ImuStream imu = ring.stream_imu();  // not Busy: the failed attempt left nothing behind
    CHECK(imu.active());
    CHECK_THROWS(ring.stream_imu(), Busy);  // but two at once is
    CHECK(imu.active());
}

TEST(session, qvar_is_reported_only_by_a_ring_with_the_electrode) {
    for (const bool wired : {true, false}) {
        auto t = std::make_shared<MockTransport>();
        t->edit_device([wired](mock::Device& d) { d.qvar = wired; });
        Ring ring = Ring::connect(options_for(t));
        CHECK_EQ(ring.info().capabilities.qvar, wired);
        ImuStream imu = ring.stream_imu();
        mock::RawSample first = one_g();
        first.qvar = 156;
        mock::RawSample second = one_g();
        second.qvar = -78;
        CHECK(t->notify(Channel::Imu, mock::imu_payload(0, 1000, {first, second}, 0x1111, true)));
        ImuBatch batch;
        CHECK(imu.pop(batch, 2s));
        CHECK_EQ(batch.samples.size(), 2u);
        CHECK_EQ(batch.samples[0].qvar_mv.has_value(), wired);
        CHECK_EQ(batch.samples[1].qvar_mv.has_value(), wired);
        CHECK_EQ(imu.latest()->qvar_mv.has_value(), wired);
        if (wired) {
            CHECK_EQ(*batch.samples[0].qvar_mv, 2.0);
            CHECK_EQ(*batch.samples[1].qvar_mv, -1.0);
            CHECK_EQ(*imu.latest()->qvar_mv, -1.0);
        }
        CHECK_NEAR(batch.samples[0].accel_g.z, 1.0, 0.001);
    }
}

TEST(session, orientation_needs_the_capability) {
    auto t = std::make_shared<MockTransport>();
    t->edit_device([](mock::Device& d) { d.orientation = false; });
    Ring ring = Ring::connect(options_for(t));
    StreamOptions o;
    o.orientation = true;
    CHECK_THROWS(ring.stream_imu(o), Unsupported);
    ImuConfig config;
    config.orientation = true;
    CHECK_THROWS(ring.set_imu_config(config), Unsupported);
    CHECK(t->commands().empty());  // Refused locally.
    CHECK(!t->subscribed(Channel::Imu));
    ImuStream imu = ring.stream_imu();  // Without orientation it works.
    CHECK(imu.active());
}

TEST(session, orientation_stream_and_zero) {
    auto t = std::make_shared<MockTransport>();
    Ring ring = Ring::connect(options_for(t));
    StreamOptions o;
    o.orientation = true;
    ImuStream imu = ring.stream_imu(o);
    CHECK(std::get<codec::SetImuConfig>(t->decoded_commands()[1].command).config.orientation);
    CHECK(!imu.zero());  // nothing to zero against yet

    // Half-turn-free pose: 90 degrees about Z -> x=y=0, z=sin(45 deg).
    const std::int16_t z90 = 23170;  // 0.70711 * 32767
    const std::vector<std::int16_t> pose = {0, 0, z90, 0, 0, z90};
    CHECK(t->notify(Channel::Imu,
                    mock::imu_payload(0, 1000, {one_g(), one_g()}, 0x1111, true, 240, pose)));
    ImuBatch batch;
    CHECK(imu.pop(batch, 2s));
    CHECK(batch.samples[1].orientation.has_value());
    CHECK_NEAR(batch.samples[1].orientation->z, 0.70711, 1e-4);
    CHECK_NEAR(batch.samples[1].orientation->euler().yaw_deg, 90.0, 0.01);

    CHECK(imu.zero());
    CHECK(t->notify(Channel::Imu,
                    mock::imu_payload(1, 9000, {one_g(), one_g()}, 0x1111, false, 240, pose)));
    CHECK(imu.pop(batch, 2s));
    // The same pose now reads as the identity.
    CHECK_NEAR(batch.samples[0].orientation->w, 1.0, 1e-9);
    CHECK_NEAR(batch.samples[0].orientation->z, 0.0, 1e-9);
    CHECK_NEAR(imu.latest()->orientation->w, 1.0, 1e-9);

    imu.clear_zero();
    CHECK(t->notify(Channel::Imu,
                    mock::imu_payload(2, 17000, {one_g(), one_g()}, 0x1111, false, 240, pose)));
    CHECK(imu.pop(batch, 2s));
    CHECK_NEAR(batch.samples[0].orientation->z, 0.70711, 1e-4);
    CHECK_EQ(t->count("set_imu_config"), 1u);  // zeroing never talks to the ring
}

TEST(session, stream_queue_overflow_is_counted_not_silent) {
    auto t = std::make_shared<MockTransport>();
    Ring ring = Ring::connect(options_for(t));
    StreamOptions o;
    o.queue_capacity = 3;
    ImuStream imu = ring.stream_imu(o);
    std::atomic<int> seen{0};
    imu.on_batch([&](const ImuBatch&) { ++seen; });
    for (std::uint32_t seq = 0; seq < 10; ++seq) {
        CHECK(t->notify(Channel::Imu, mock::imu_payload(seq, 1000000 + seq * 8333,
                                                        {one_g(), one_g()}, 0x1111, seq == 0)));
    }
    CHECK(wait_until([&] { return seen.load() == 10; }));
    CHECK(wait_until([&] { return imu.stats().queue_overflow == 7; }));
    const StreamStats stats = imu.stats();
    CHECK_EQ(stats.queue_overflow, 7ull);
    CHECK_EQ(stats.drops, 0ull);  // Nothing was lost on the air.
    // The queue holds the newest three, in order; latest() is the newest sample.
    ImuBatch batch;
    for (std::uint32_t expected : {7u, 8u, 9u}) {
        CHECK(imu.pop(batch, 1s));
        CHECK_EQ(batch.seq, expected);
    }
    CHECK(!imu.pop(batch, 10ms));
    CHECK_EQ(imu.latest()->t_dev_us, 1000000ull + 9 * 8333 + 4167);
    StreamOptions bad;
    bad.queue_capacity = 0;
    imu.stop();
    CHECK_THROWS(ring.stream_imu(bad), InvalidArgument);
}

// --- callbacks ---------------------------------------------------------------

TEST(session, touch_callbacks_subscribe_on_demand) {
    auto t = std::make_shared<MockTransport>();
    Ring ring = Ring::connect(options_for(t));
    std::mutex mutex;
    std::vector<TouchFrame> frames;
    const CallbackId id = ring.on_touch([&](const TouchFrame& f) {
        std::lock_guard<std::mutex> lock(mutex);
        frames.push_back(f);
    });
    CHECK(t->subscribed(Channel::Touch));
    CHECK(t->commands().empty());  // Touch needs no start command.
    CHECK(t->notify(Channel::Touch,
                    mock::touch_payload(700000, true, 470, {0, 120, 255, 80, 0, 0}, 0x1111)));
    CHECK(t->notify(Channel::Touch, mock::touch_payload(720000, false, -1, {}, 0x1111)));
    CHECK(wait_until([&] {
        std::lock_guard<std::mutex> lock(mutex);
        return frames.size() == 2;
    }));
    {
        std::lock_guard<std::mutex> lock(mutex);
        CHECK(frames[0].active);
        CHECK_NEAR(*frames[0].position, 0.47, 1e-12);
        CHECK_EQ(frames[0].sensors.size(), 6u);
        CHECK_EQ(frames[0].t_dev_us, 700000ull);
        CHECK_NEAR(frames[0].t_host, wall_now(), 1.0);
        CHECK(!frames[1].active);
        CHECK(!frames[1].position.has_value());
        CHECK(frames[1].t_host > frames[0].t_host);
    }
    // A second listener shares the subscription; removing the last ends it.
    const CallbackId second = ring.on_touch([](const TouchFrame&) {});
    ring.remove_callback(id);
    CHECK(t->subscribed(Channel::Touch));
    ring.remove_callback(second);
    CHECK(!t->subscribed(Channel::Touch));
    CHECK(!t->notify(Channel::Touch, mock::touch_payload(1, true, 1, {}, 0x1111)));
    std::lock_guard<std::mutex> lock(mutex);
    CHECK_EQ(frames.size(), 2u);
}

TEST(session, touch_keeps_the_ring_out_of_idle) {
    auto t = std::make_shared<MockTransport>();
    Ring ring = Ring::connect(options_for(t));
    ring.on_touch([](const TouchFrame&) {});
    {
        ImuStream imu = ring.stream_imu();
    }
    // With a touch listener the stream's exit does not request IDLE.
    CHECK(t->commands() ==
          names({"set_stream_profile", "set_imu_config", "start_stream", "stop_stream"}));
}

TEST(session, status_and_log_notifications) {
    auto t = std::make_shared<MockTransport>();
    Ring ring = Ring::connect(options_for(t));
    std::atomic<int> status_calls{0};
    std::atomic<std::uint32_t> drops{0};
    ring.on_status([&](const DeviceStatus& s) {
        drops = s.drops;
        ++status_calls;
    });
    std::mutex mutex;
    std::vector<LogMessage> logs;
    ring.on_log([&](const LogMessage& m) {
        std::lock_guard<std::mutex> lock(mutex);
        logs.push_back(m);
    });

    mock::StatusFields fields;
    fields.boot_id = 0x1111;
    fields.drops = 17;
    fields.conn_interval_us = 7500;
    CHECK(t->notify(Channel::Status, mock::status_payload(fields)));
    CHECK(wait_until([&] { return status_calls.load() == 1; }));
    CHECK_EQ(drops.load(), 17u);
    CHECK_EQ(ring.cached_status().drops, 17u);
    CHECK_NEAR(ring.cached_status().link.conn_interval_ms, 7.5, 1e-12);

    pbwire::Writer log;
    log.varint(1, 3).varint(2, 1234).str(3, "touch i2c nak");
    pbwire::Writer event;
    event.msg(2, log);
    CHECK(t->notify(Channel::Event, event.data()));
    CHECK(wait_until([&] {
        std::lock_guard<std::mutex> lock(mutex);
        return logs.size() == 1;
    }));
    std::lock_guard<std::mutex> lock(mutex);
    CHECK(logs[0].level == LogLevel::Error);
    CHECK_EQ(logs[0].text, std::string("touch i2c nak"));
}

TEST(session, malformed_payloads_are_dropped_not_fatal) {
    auto t = std::make_shared<MockTransport>();
    Ring ring = Ring::connect(options_for(t));
    ImuStream imu = ring.stream_imu();
    CHECK(t->notify(Channel::Imu, Bytes{0x22, 0x7f, 0x01}));        // truncated
    CHECK(t->notify(Channel::Event, Bytes{0xff, 0xff, 0xff}));      // garbage
    CHECK(t->notify(Channel::Imu, mock::imu_payload(0, 1000, {one_g()}, 0x1111, true)));
    ImuBatch batch;
    CHECK(imu.pop(batch, 2s));
    CHECK_EQ(batch.seq, 0u);
    CHECK(ring.is_connected());
    ring.start_stream();  // Commands still work.
}

TEST(session, blocking_calls_inside_callbacks_are_refused) {
    auto t = std::make_shared<MockTransport>();
    Ring ring = Ring::connect(options_for(t));
    std::atomic<int> busy{0};
    std::atomic<int> called{0};
    ring.on_touch([&](const TouchFrame&) {
        try {
            ring.start_stream();
        } catch (const Busy&) {
            ++busy;
        }
        try {
            ring.status();
        } catch (const Busy&) {
            ++busy;
        }
        (void)ring.info();           // Non-blocking calls are fine.
        (void)ring.is_connected();
        ++called;
    });
    CHECK(t->notify(Channel::Touch, mock::touch_payload(1, true, 1, {}, 0x1111)));
    CHECK(wait_until([&] { return called.load() == 1; }));
    CHECK_EQ(busy.load(), 2);
    CHECK(t->commands().empty());
    ring.start_stream();  // From a user thread it works, and the session is intact.
}

// --- reconnection -------------------------------------------------------------

TEST(session, reconnect_restores_the_stream_with_a_boundary) {
    auto t = std::make_shared<MockTransport>();
    Ring ring = Ring::connect(options_for(t));
    Events events;
    events.attach(ring);
    ring.on_touch([](const TouchFrame&) {});
    StreamOptions o;
    o.profile = Profile::Record;
    o.odr_hz = 120;
    ImuStream imu = ring.stream_imu(o);
    CHECK(t->notify(Channel::Imu, mock::imu_payload(0, 1000000, {one_g()}, 0x1111, true, 120)));
    ImuBatch batch;
    CHECK(imu.pop(batch, 2s));
    t->clear_commands();

    t->drop_link();
    CHECK(wait_until([&] { return events.count(ConnectionEvent::Kind::Connected) == 1; }));
    CHECK_EQ(events.count(ConnectionEvent::Kind::Disconnected), 1u);
    CHECK_EQ(events.last(ConnectionEvent::Kind::Disconnected).reason, std::string("LINK_LOST"));
    CHECK_EQ(events.count(ConnectionEvent::Kind::Reconnecting), 1u);
    CHECK_EQ(events.last(ConnectionEvent::Kind::Reconnecting).attempt, 1u);
    CHECK_EQ(events.last(ConnectionEvent::Kind::Connected).serial,
             std::string("0123456789abcdef"));
    CHECK(ring.is_connected());
    CHECK_EQ(t->connect_count(), 2);
    // Subscriptions and the stream are back, with the stream's own settings.
    CHECK(t->subscribed(Channel::Event));
    CHECK(t->subscribed(Channel::Imu));
    CHECK(t->subscribed(Channel::Touch));
    CHECK(t->commands() == names({"set_stream_profile", "set_imu_config", "start_stream"}));
    const auto sent = t->decoded_commands();
    CHECK(std::get<codec::SetStreamProfile>(sent[0].command).profile == Profile::Record);
    CHECK_EQ(std::get<codec::SetImuConfig>(sent[1].command).config.odr_hz, 120u);
    CHECK_EQ(std::get<codec::SetImuConfig>(sent[1].command).config.batch_size, 12u);
    CHECK(imu.active());

    // Same boot, so the firmware does not flag a boundary; the SDK does, and
    // the sequence gap across the outage is not counted as loss.
    CHECK(t->notify(Channel::Imu, mock::imu_payload(40, 3000000, {one_g()}, 0x1111, false, 120)));
    CHECK(imu.pop(batch, 2s));
    CHECK_EQ(batch.seq, 40u);
    CHECK(batch.stream_boundary);
    CHECK(t->notify(Channel::Imu, mock::imu_payload(41, 3100000, {one_g()}, 0x1111, false, 120)));
    CHECK(imu.pop(batch, 2s));
    CHECK(!batch.stream_boundary);
    CHECK_EQ(imu.stats().drops, 0ull);
    CHECK_EQ(imu.stats().boundaries, 2ull);
}

TEST(session, reconnect_retries_with_backoff) {
    auto t = std::make_shared<MockTransport>();
    Ring ring = Ring::connect(options_for(t));
    Events events;
    events.attach(ring);
    t->fail_connects(3);
    t->drop_link();
    CHECK(wait_until([&] { return events.count(ConnectionEvent::Kind::Connected) == 1; }));
    CHECK_EQ(events.count(ConnectionEvent::Kind::Reconnecting), 4u);
    CHECK_EQ(events.last(ConnectionEvent::Kind::Reconnecting).attempt, 4u);
    CHECK_EQ(t->connect_count(), 5);
    ring.start_stream();
}

TEST(session, link_loss_fails_commands_in_flight) {
    auto t = std::make_shared<MockTransport>();
    ConnectOptions o = options_for(t);
    o.command_timeout = 5000ms;
    Ring ring = Ring::connect(o);
    t->ignore("start_stream");
    std::atomic<int> outcome{0};
    std::string message;
    std::thread caller([&] {
        try {
            ring.start_stream();
            outcome = 1;
        } catch (const Disconnected& e) {
            message = e.what();
            outcome = 2;
        } catch (const std::exception&) {
            outcome = 3;
        }
    });
    CHECK(wait_until([&] { return t->count("start_stream") == 1; }));
    const auto start = std::chrono::steady_clock::now();
    t->drop_link();
    caller.join();
    CHECK(std::chrono::steady_clock::now() - start < 2s);  // not the 5 s timeout
    CHECK_EQ(outcome.load(), 2);
    CHECK(message.find("LINK_LOST") != std::string::npos);
    CHECK(message.find("not retried") != std::string::npos);
    // The command is not replayed after the reconnection.
    CHECK(wait_until([&] { return ring.is_connected(); }));
    CHECK_EQ(t->count("start_stream"), 1u);
}

TEST(session, reconnect_refuses_another_ring) {
    auto t = std::make_shared<MockTransport>();
    Ring ring = Ring::connect(options_for(t));
    Events events;
    events.attach(ring);
    ImuStream imu = ring.stream_imu();
    // Another ring answers at the same address.
    t->edit_device([](mock::Device& d) { d.serial = "ffffffffffffffff"; });
    t->drop_link();
    CHECK(wait_until([&] { return events.count(ConnectionEvent::Kind::Failed) == 1; }));
    CHECK(events.last(ConnectionEvent::Kind::Failed).reason.find("ffffffffffffffff") !=
          std::string::npos);
    CHECK(!ring.is_connected());
    CHECK(!t->connected());
    CHECK_EQ(events.count(ConnectionEvent::Kind::Connected), 0u);
    CHECK_EQ(ring.info().serial, std::string("0123456789abcdef"));  // still the original
    ImuBatch batch;
    CHECK_THROWS(imu.pop(batch, 1s), IdentityChanged);
    CHECK(!imu.active());
    CHECK_THROWS(ring.start_stream(), Disconnected);
    // It stays down: no further attempts.
    const int attempts = t->connect_count();
    std::this_thread::sleep_for(60ms);
    CHECK_EQ(t->connect_count(), attempts);
}

TEST(session, reconnect_detects_a_reboot_by_boot_id) {
    auto t = std::make_shared<MockTransport>();
    Ring ring = Ring::connect(options_for(t));
    Events events;
    events.attach(ring);
    ImuStream imu = ring.stream_imu();
    CHECK(t->notify(Channel::Imu, mock::imu_payload(0, 9000000, {one_g()}, 0x1111, true)));
    ImuBatch batch;
    CHECK(imu.pop(batch, 2s));
    CHECK_EQ(ring.clock().boot_id, 0x1111ull);

    // Same serial, new boot: the device time axis restarted.
    t->edit_device([](mock::Device& d) { d.boot_id = 0x2222; });
    t->drop_link();
    CHECK(wait_until([&] { return events.count(ConnectionEvent::Kind::Connected) == 1; }));
    CHECK_EQ(events.last(ConnectionEvent::Kind::Connected).boot_id, 0x2222ull);
    CHECK_EQ(ring.clock().boot_id, 0x2222ull);
    CHECK_EQ(ring.info().boot_id, 0x2222ull);

    // A delayed packet of the old boot is ignored; the new boot's small
    // timestamps map to "now", not to the past.
    CHECK(t->notify(Channel::Imu, mock::imu_payload(1, 9010000, {one_g()}, 0x1111)));
    CHECK(t->notify(Channel::Imu, mock::imu_payload(0, 20000, {one_g()}, 0x2222, true)));
    CHECK(imu.pop(batch, 2s));
    CHECK_EQ(batch.boot_id, 0x2222ull);
    CHECK_EQ(batch.t_dev_us, 20000ull);
    CHECK_NEAR(batch.t_host, wall_now(), 1.0);
    CHECK(!imu.pop(batch, 20ms));
}

TEST(session, reconnect_attempts_can_be_limited_or_disabled) {
    {
        auto t = std::make_shared<MockTransport>();
        ConnectOptions o = options_for(t);
        o.reconnect.max_attempts = 2;
        Ring ring = Ring::connect(o);
        Events events;
        events.attach(ring);
        ImuStream imu = ring.stream_imu();
        t->fail_connects(100);
        t->drop_link();
        CHECK(wait_until([&] { return events.count(ConnectionEvent::Kind::Failed) == 1; }));
        CHECK_EQ(events.count(ConnectionEvent::Kind::Reconnecting), 2u);
        CHECK_EQ(t->connect_count(), 3);
        ImuBatch batch;
        try {
            imu.pop(batch, 1s);
            CHECK(false);
        } catch (const Disconnected& e) {
            CHECK(std::string(e.what()).find("exhausted") != std::string::npos);
        }
    }
    {
        auto t = std::make_shared<MockTransport>();
        ConnectOptions o = options_for(t);
        o.reconnect.enabled = false;
        Ring ring = Ring::connect(o);
        Events events;
        events.attach(ring);
        ImuStream imu = ring.stream_imu();
        t->drop_link();
        CHECK(wait_until([&] { return events.count(ConnectionEvent::Kind::Disconnected) == 1; }));
        ImuBatch batch;
        CHECK_THROWS(imu.pop(batch, 1s), Disconnected);
        CHECK_EQ(events.count(ConnectionEvent::Kind::Reconnecting), 0u);
        CHECK_EQ(t->connect_count(), 1);
        CHECK(!ring.is_connected());
    }
}

TEST(session, close_aborts_a_reconnect_in_progress) {
    auto t = std::make_shared<MockTransport>();
    Ring ring = Ring::connect(options_for(t));
    t->block_connects(true);
    t->drop_link();
    CHECK(wait_until([&] { return t->connect_count() == 2; }));  // blocked inside connect()
    const auto start = std::chrono::steady_clock::now();
    ring.close();
    CHECK(std::chrono::steady_clock::now() - start < 1s);
    CHECK(!ring.is_connected());
}

TEST(session, close_fails_waiting_commands) {
    auto t = std::make_shared<MockTransport>();
    ConnectOptions o = options_for(t);
    o.command_timeout = 5000ms;
    Ring ring = Ring::connect(o);
    t->ignore("stop_stream");
    std::atomic<int> outcome{0};
    std::thread caller([&] {
        try {
            ring.stop_stream();
            outcome = 1;
        } catch (const Disconnected&) {
            outcome = 2;
        } catch (const std::exception&) {
            outcome = 3;
        }
    });
    CHECK(wait_until([&] { return t->count("stop_stream") == 1; }));
    const auto start = std::chrono::steady_clock::now();
    ring.close();
    caller.join();
    CHECK(std::chrono::steady_clock::now() - start < 2s);
    CHECK_EQ(outcome.load(), 2);
}

// --- clock --------------------------------------------------------------------

TEST(session, clock_is_calibrated_on_connect_and_after_reconnect) {
    auto t = std::make_shared<MockTransport>();
    ConnectOptions o = options_for(t);
    o.auto_clock_sync = true;
    Ring ring = Ring::connect(o);
    Events events;
    events.attach(ring);
    CHECK_EQ(t->count("get_device_time"), 8u);
    ClockState state = ring.clock();
    CHECK(state.quality == ClockQuality::Synced);
    CHECK(state.calibration.has_value());
    CHECK_EQ(state.calibration->calibration_id, 1u);
    CHECK_EQ(state.calibration->boot_id, 0x1111ull);
    CHECK_EQ(state.calibration->probes.size(), 8u);
    CHECK(state.calibration->rtt_us < 100000.0);
    // The mock's device clock runs 100 s ahead of the host monotonic clock
    // (ahead, so that it is never negative on a freshly booted machine).
    CHECK_NEAR(state.calibration->intercept_s, -100.0, 0.05);

    // Samples are mapped through the calibration: device "now" is host "now",
    // whatever the arrival time says.
    ImuStream imu = ring.stream_imu();
    const std::uint64_t dev_now = MockTransport::device_now_us();
    CHECK(t->notify(Channel::Imu, mock::imu_payload(0, dev_now, {one_g()}, 0x1111, true),
                    monotonic_now() + 5.0));  // a "late" arrival stamp
    ImuBatch batch;
    CHECK(imu.pop(batch, 2s));
    CHECK_EQ(batch.calibration_id, 1u);
    CHECK_NEAR(batch.t_host, wall_now(), 0.5);
    CHECK_NEAR(*batch.t_arrival_host - batch.t_host, 5.0, 0.5);

    // A manual calibration replaces it.
    const ClockSync manual = ring.sync_clock();
    CHECK_EQ(manual.calibration_id, 2u);
    CHECK_EQ(t->count("get_device_time"), 16u);

    // Reconnection recalibrates; a reboot starts a new mapping.
    t->edit_device([](mock::Device& d) { d.boot_id = 0x3333; });
    t->drop_link();
    CHECK(wait_until([&] { return events.count(ConnectionEvent::Kind::Connected) == 1; }));
    state = ring.clock();
    CHECK_EQ(state.boot_id, 0x3333ull);
    CHECK(state.quality == ClockQuality::Synced);
    CHECK_EQ(state.calibration->boot_id, 0x3333ull);
    CHECK_EQ(t->count("get_device_time"), 24u);
}

TEST(session, clock_calibration_failure_is_not_fatal) {
    auto t = std::make_shared<MockTransport>();
    t->ignore("get_device_time");
    ConnectOptions o = options_for(t);
    o.auto_clock_sync = true;
    o.command_timeout = 50ms;
    Ring ring = Ring::connect(o);  // connects despite the failed calibration
    CHECK(ring.is_connected());
    ClockState state = ring.clock();
    CHECK(state.quality == ClockQuality::Unsynced);
    CHECK(!state.error.empty());
    CHECK_THROWS(ring.sync_clock(), Timeout);
    // Timestamps fall back to the passive estimate.
    ImuStream imu = ring.stream_imu();
    CHECK(t->notify(Channel::Imu, mock::imu_payload(0, 1000, {one_g()}, 0x1111, true)));
    ImuBatch batch;
    CHECK(imu.pop(batch, 2s));
    CHECK_EQ(batch.calibration_id, 0u);
    CHECK_NEAR(batch.t_host, wall_now(), 1.0);
}

// --- power --------------------------------------------------------------------

TEST(session, standby_is_deliberate_and_does_not_reconnect) {
    auto t = std::make_shared<MockTransport>();
    Ring ring = Ring::connect(options_for(t));
    Events events;
    events.attach(ring);
    ring.standby(confirm_device_off);
    const auto sent = t->decoded_commands();
    CHECK_EQ(sent.size(), 1u);
    CHECK(std::get<codec::PowerCommand>(sent[0].command).action == PowerAction::Standby);
    t->drop_link();  // the ring turns itself off
    CHECK(wait_until([&] { return events.count(ConnectionEvent::Kind::Disconnected) == 1; }));
    CHECK_EQ(events.last(ConnectionEvent::Kind::Disconnected).reason, std::string("STANDBY"));
    std::this_thread::sleep_for(60ms);
    CHECK_EQ(events.count(ConnectionEvent::Kind::Reconnecting), 0u);
    CHECK_EQ(events.count(ConnectionEvent::Kind::Failed), 0u);
    CHECK_EQ(t->connect_count(), 1);
    CHECK(!ring.is_connected());
}

TEST(session, rejected_ship_keeps_the_connection_managed) {
    auto t = std::make_shared<MockTransport>();
    Ring ring = Ring::connect(options_for(t));
    Events events;
    events.attach(ring);
    t->reject("power", AckStatus::Unsupported, "charger required");
    try {
        ring.ship(confirm_device_off);
        CHECK(false);
    } catch (const CommandError& e) {
        CHECK(e.status() == AckStatus::Unsupported);
        CHECK_EQ(e.detail(), std::string("charger required"));
    }
    CHECK(std::get<codec::PowerCommand>(t->decoded_commands()[0].command).action ==
          PowerAction::Ship);
    CHECK(ring.is_connected());
    // The ring stayed on, so a later loss of the link is an ordinary one.
    t->drop_link();
    CHECK(wait_until([&] { return events.count(ConnectionEvent::Kind::Connected) == 1; }));
    CHECK_EQ(events.last(ConnectionEvent::Kind::Disconnected).reason, std::string("LINK_LOST"));
}

TEST(session, reboot_waits_for_the_same_ring) {
    auto t = std::make_shared<MockTransport>();
    ConnectOptions o = options_for(t);
    o.reconnect.enabled = false;  // reboot() reconnects regardless of the policy
    Ring ring = Ring::connect(o);
    t->reboot_on_power(true);
    CHECK(ring.reboot(confirm_device_off) == RebootKind::Soft);
    CHECK(ring.is_connected());
    CHECK_EQ(ring.clock().boot_id, 0x1112ull);
    CHECK_EQ(t->connect_count(), 2);
    CHECK(std::get<codec::PowerCommand>(t->decoded_commands().back().command).action ==
          PowerAction::RebootSoft);

    // Hard reset on battery is not available on this ring: soft is used and reported.
    CHECK(ring.reboot(confirm_device_off, RebootKind::Hard) == RebootKind::Soft);
    CHECK(std::get<codec::PowerCommand>(t->decoded_commands().back().command).action ==
          PowerAction::RebootSoft);
    CHECK_EQ(ring.clock().boot_id, 0x1113ull);

    // After reboot() the policy is off again: an ordinary loss stays down.
    t->drop_link();
    CHECK(wait_until([&] { return !ring.is_connected(); }));
    std::this_thread::sleep_for(40ms);
    CHECK_EQ(t->connect_count(), 3);
}

TEST(session, reboot_hard_on_charger_and_timeout) {
    auto t = std::make_shared<MockTransport>();
    t->edit_device([](mock::Device& d) { d.vin_present = true; });
    Ring ring = Ring::connect(options_for(t));
    t->reboot_on_power(true);
    CHECK(ring.reboot(confirm_device_off, RebootKind::Hard) == RebootKind::Hard);
    CHECK(std::get<codec::PowerCommand>(t->decoded_commands().back().command).action ==
          PowerAction::RebootHard);

    // A ring that acknowledges but never comes back.
    t->reboot_on_power(false);
    CHECK_THROWS(ring.reboot(confirm_device_off, RebootKind::Soft, 80ms), Timeout);
}
