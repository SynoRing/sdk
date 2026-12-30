// SPDX-License-Identifier: Apache-2.0
#include <cmath>
#include <variant>

#include "dump_format.hpp"
#include "harness.hpp"
#include "mock_transport.hpp"
#include "pbwire.hpp"
#include "synosdk/synosdk.hpp"

using namespace synosdk;
using pbwire::Writer;

namespace {

const pbwire::Field& need(const std::vector<pbwire::Field>& fields, std::uint32_t number) {
    const pbwire::Field* f = pbwire::find(fields, number);
    if (f == nullptr) {
        throw harness::Failure("missing field " + std::to_string(number));
    }
    return *f;
}

}  // namespace

// --- DeviceInfo / DeviceStatus --------------------------------------------

TEST(codec, info_decodes_identity_and_capabilities) {
    mock::Device d;
    d.serial = "00112233aabbccdd";
    d.boot_id = 0xfedcba9876543210ull;
    const DeviceInfo info = codec::decode_info(mock::info_payload(d), "AA:BB");
    CHECK_EQ(info.serial, std::string("00112233aabbccdd"));
    CHECK_EQ(info.model, std::string("SynoRing"));
    CHECK_EQ(info.hw_revision, std::string("v4"));
    CHECK_EQ(info.fw_version, std::string("0.1.0"));
    CHECK_EQ(info.proto_version, 101u);
    CHECK_EQ(format_protocol_version(info.proto_version), std::string("0.1.1"));
    CHECK_EQ(info.address, std::string("AA:BB"));
    CHECK_EQ(info.name, std::string("SynoRing_cdef"));
    CHECK_EQ(info.boot_id, 0xfedcba9876543210ull);
    CHECK_EQ(boot_id_hex(info.boot_id), std::string("fedcba9876543210"));
    CHECK_EQ(boot_id_hex(0), std::string());
    CHECK_EQ(info.imu.model, std::string("LSM6DSV16X"));
    CHECK(info.imu.present);
    CHECK_EQ(info.touch.electrodes, 6u);
    const Capabilities& caps = info.capabilities;
    CHECK_EQ(caps.odr_hz.size(), 4u);
    CHECK_EQ(caps.odr_hz[3], 480u);
    CHECK_EQ(caps.accel_fs_g[1], 4u);
    CHECK_EQ(caps.gyro_fs_dps[3], 2000u);
    CHECK_EQ(caps.batch_min, 1u);
    CHECK_EQ(caps.batch_max, 12u);
    CHECK_EQ(caps.profiles.size(), 5u);
    CHECK(caps.profiles[4] == Profile::Custom);
    CHECK(caps.ota);
    CHECK(caps.orientation);
    CHECK_EQ(caps.orientation_max_hz, 240u);
    CHECK(!caps.qvar);
    d.qvar = true;
    CHECK(codec::decode_info(mock::info_payload(d)).capabilities.qvar);
}

TEST(codec, info_accepts_unpacked_repeated_and_unknown_fields) {
    // Repeated scalars one element at a time, plus fields from a future
    // protocol revision (numbers 60 and 61) that must be skipped.
    Writer caps;
    caps.varint(1, 120).varint(1, 240).varint(60, 7).varint(4, 1).varint(5, 12);
    Writer info;
    info.varint(1, 3).str(2, "abc").msg(8, caps).str(61, "future").f64(62, 1.5);
    const DeviceInfo decoded = codec::decode_info(info.data());
    CHECK_EQ(decoded.serial, std::string("abc"));
    CHECK_EQ(decoded.capabilities.odr_hz.size(), 2u);
    CHECK_EQ(decoded.capabilities.odr_hz[1], 240u);
    CHECK(!decoded.capabilities.orientation);
    CHECK_EQ(decoded.boot_id, 0ull);
}

TEST(codec, status_decodes_state_and_optional_fields) {
    Writer power;
    power.varint(1, 2).varint(2, 1).varint(3, 1);  // wake MOTION, last off SHIP
    Writer supply;
    supply.varint(1, 1795).varint(2, 1).varint(3, 1).varint(4, 0).varint(5, 1).varint(6, 3);
    Writer touch;
    touch.varint(1, 180).varint(2, 140).varint(3, 50).varint(4, 40).varint(5, 3);
    Writer st;
    st.varint(1, 87)  // battery_pct
        .varint(2, 1)
        .str(3, "0.1.1")
        .varint(4, 5000)
        .varint(6, 1)
        .varint(7, 480)
        .varint(8, 8)
        .varint(9, 500)
        .varint(10, 4)
        .varint(11, 2)
        .varint(12, 37500)
        .varint(13, 2)
        .varint(14, 2)
        .msg(15, power)
        .varint(16, 1)
        .varint(17, 1)
        .varint(18, 9)
        .msg(19, supply)
        .msg(20, touch)
        .varint(21, 0xabcull)
        .varint(23, 1);
    const DeviceStatus s = codec::decode_status(st.data());
    CHECK_EQ(s.battery.percent.value_or(0), 87);
    CHECK(s.battery.charging);
    CHECK(s.battery.vin_present);
    CHECK(s.battery.charge_done);
    CHECK(s.battery.low.has_value() && *s.battery.low);
    CHECK_EQ(s.battery.supply_mv.value_or(0), 1795u);
    CHECK(s.battery.pmic_uvlo.has_value() && !*s.battery.pmic_uvlo);
    CHECK_EQ(s.battery.warning_sources, 3u);
    CHECK_EQ(s.uptime.count(), 5000);
    CHECK(s.streaming);
    CHECK_EQ(s.imu_config.odr_hz, 480u);
    CHECK_EQ(s.imu_config.accel_fs_g, 8u);
    CHECK_EQ(s.imu_config.gyro_fs_dps, 500u);
    CHECK_EQ(s.imu_config.batch_size, 4u);
    CHECK(s.imu_config.orientation);
    CHECK(s.profile == Profile::Record);
    CHECK_NEAR(s.link.conn_interval_ms, 37.5, 1e-12);
    CHECK_EQ(s.link.latency, 2u);
    CHECK_EQ(s.link.phy, 2u);
    CHECK(s.power.wake_reason == WakeReason::Motion);
    CHECK(s.power.last_off_reason.has_value());
    CHECK(*s.power.last_off_reason == PowerAction::Ship);
    CHECK_EQ(s.drops, 9u);
    CHECK(s.touch_config.has_value());
    CHECK(*s.touch_config == TouchConfig{});
    CHECK_EQ(s.boot_id, 0xabcull);
    CHECK_EQ(s.fw_version, std::string("0.1.1"));
    CHECK(!s.power_diagnostics.has_value());
}

TEST(codec, status_decodes_per_electrode_touch_tuning) {
    Writer touch;
    touch.varint(1, 75)
        .varint(2, 55)
        .varint(3, 25)
        .varint(4, 60)
        .varint(5, 1)
        .packed_sint(6, {-1, 0, 1, 0, 0, 2})
        .packed(7, {222, 100, 100, 100, 100, 25});
    Writer st;
    st.msg(20, touch);
    const TouchConfig config = *codec::decode_status(st.data()).touch_config;
    CHECK_EQ(config.sensitivity, 1u);
    CHECK(config.electrode_sensitivity_offset == std::vector<std::int32_t>({-1, 0, 1, 0, 0, 2}));
    CHECK(config.electrode_gain_pct == std::vector<std::uint32_t>({222, 100, 100, 100, 100, 25}));
    // The lists take part in comparison.
    TouchConfig other = config;
    CHECK(other == config);
    other.electrode_gain_pct[0] = 221;
    CHECK(other != config);
    other = config;
    other.electrode_sensitivity_offset.clear();
    CHECK(other != config);

    // A ring older than 0.1.1 sends neither list.
    Writer plain;
    plain.varint(1, 75).varint(2, 55).varint(3, 25).varint(4, 60).varint(5, 1);
    Writer old;
    old.msg(20, plain);
    const TouchConfig bare = *codec::decode_status(old.data()).touch_config;
    CHECK(bare.electrode_sensitivity_offset.empty());
    CHECK(bare.electrode_gain_pct.empty());

    // The protocol allows six entries; a seventh makes the payload invalid.
    Writer long_list;
    long_list.packed(7, {100, 100, 100, 100, 100, 100, 100});
    Writer bad;
    bad.msg(20, long_list);
    CHECK_THROWS(codec::decode_status(bad.data()), DecodeError);
}

TEST(codec, status_defaults_mean_unknown_not_false) {
    const DeviceStatus s = codec::decode_status(Bytes{});
    CHECK(!s.battery.percent.has_value());  // 0 on the wire: no estimate
    CHECK(!s.battery.low.has_value());
    CHECK(!s.battery.supply_mv.has_value());
    CHECK(!s.battery.pmic_uvlo.has_value());
    CHECK(!s.power.last_off_reason.has_value());
    CHECK(!s.touch_config.has_value());
    CHECK(s.profile == Profile::Idle);
    CHECK(!s.imu_config.orientation);
    CHECK_EQ(s.boot_id, 0ull);
}

TEST(codec, status_keeps_unknown_enum_values) {
    // Values newer firmware might send; they must survive as numbers and not
    // trip undefined behaviour (this test runs under UBSan).
    Writer power;
    power.varint(1, 77).varint(2, 55).varint(3, 1);
    Writer st;
    st.varint(11, 9).msg(15, power);
    const DeviceStatus s = codec::decode_status(st.data());
    CHECK_EQ(static_cast<std::uint32_t>(s.profile), 9u);
    CHECK_EQ(static_cast<std::uint32_t>(s.power.wake_reason), 77u);
    CHECK_EQ(static_cast<std::uint32_t>(*s.power.last_off_reason), 55u);
    CHECK_EQ(std::string(to_string(s.profile)), std::string("unknown"));
}

TEST(codec, status_power_diagnostics) {
    Writer checkpoint;
    checkpoint.varint(1, 0x77).varint(2, 5).varint(3, 123456).varint(4, 3).varint(5, 2).varint(
        6, 3);
    checkpoint.sint(7, -5).varint(8, 2);
    Writer boot;
    boot.varint(1, 0x10000).varint(2, 1).varint(5, 1).varint(6, 1).msg(7, checkpoint);
    Writer diag;
    diag.varint(1, 1)
        .varint(2, 42)
        .varint(3, 1000)
        .bytes(4, Bytes{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11})
        .varint(5, 0x7fd)
        .sint(6, -121)
        .varint(7, 2)
        .varint(9, 1)
        .varint(10, 1)
        .varint(11, 5)
        .varint(12, 32 | 4096)
        .msg(14, boot)
        .varint(15, 2000)
        .varint(16, 2);
    Writer st;
    st.msg(22, diag);
    const DeviceStatus s = codec::decode_status(st.data());
    CHECK(s.power_diagnostics.has_value());
    const diagnostics::PowerDiagnostics& d = *s.power_diagnostics;
    CHECK_EQ(d.schema_version, 1u);
    CHECK_EQ(d.sample_seq, 42u);
    CHECK_EQ(d.io_error, -121);
    CHECK(d.input_state == diagnostics::PowerInputState::Valid);
    CHECK(d.charge_state == diagnostics::PowerChargeState::PossibleCharging);
    CHECK((d.reason_mask & diagnostics::PowerReasonBatOcp) != 0);
    CHECK(d.raw_presence == diagnostics::PowerRawPresence::Full);
    CHECK(d.contract_errors().empty());
    CHECK_EQ(static_cast<int>(d.register_value(0).value_or(0)), 1);
    CHECK(!d.register_value(1).has_value());  // validity bit 1 is clear in 0x7fd
    CHECK_EQ(static_cast<int>(d.register_value(10).value_or(0)), 11);
    CHECK_THROWS(d.register_value(11), InvalidArgument);
    CHECK(d.boot.has_value());
    CHECK(d.boot->resetreas_valid);
    CHECK(d.boot->capture_stage == diagnostics::BootCaptureStage::EarlyApplication);
    CHECK(d.boot->previous_checkpoint.has_value());
    const diagnostics::PowerCheckpoint& c = *d.boot->previous_checkpoint;
    CHECK_EQ(c.boot_id, 0x77ull);
    CHECK(c.kind == diagnostics::PowerCheckpointKind::PowerAction);
    CHECK(c.power_action == diagnostics::DiagnosticPowerAction::Ship);
    CHECK(c.action_outcome == diagnostics::PowerActionOutcome::Failed);
    CHECK_EQ(c.action_error, -5);
    CHECK(c.source == diagnostics::PowerCheckpointSource::Nvs);

    // Contract violations stay visible instead of being papered over.
    Writer omitted;
    omitted.varint(1, 2).bytes(4, Bytes{9}).varint(16, 1);
    Writer st2;
    st2.msg(22, omitted);
    const auto bad = *codec::decode_status(st2.data()).power_diagnostics;
    const auto errors = bad.contract_errors();
    CHECK_EQ(errors.size(), 2u);
    CHECK_EQ(errors[0], std::string("unsupported_schema_version"));
    CHECK_EQ(errors[1], std::string("omitted_raw_nonempty"));
    CHECK(!bad.register_value(0).has_value());
}

// --- IMU -------------------------------------------------------------------

TEST(codec, imu_unit_conversion_for_every_full_scale) {
    const Bytes payload = mock::imu_payload(7, 1000000, {{8197, -8197, 1, 100, -100, 32767}}, 0);
    struct Row {
        std::uint32_t accel_fs;
        double accel_scale;
        std::uint32_t gyro_fs;
        double gyro_scale;
    };
    const Row rows[] = {{2, 0.000061, 250, 0.00875},
                        {4, 0.000122, 500, 0.0175},
                        {8, 0.000244, 1000, 0.035},
                        {16, 0.000488, 2000, 0.07}};
    for (const Row& row : rows) {
        ImuConfig config;
        config.accel_fs_g = row.accel_fs;
        config.gyro_fs_dps = row.gyro_fs;
        const ImuBatch b = codec::decode_imu(payload, config);
        CHECK_EQ(b.samples.size(), 1u);
        const ImuSample& s = b.samples[0];
        // Exactly raw * scale in double arithmetic, as the reference does.
        CHECK_EQ(s.accel_g.x, 8197 * row.accel_scale);
        CHECK_EQ(s.accel_g.y, -8197 * row.accel_scale);
        CHECK_EQ(s.accel_g.z, 1 * row.accel_scale);
        CHECK_EQ(s.gyro_dps.x, 100 * row.gyro_scale);
        CHECK_EQ(s.gyro_dps.y, -100 * row.gyro_scale);
        CHECK_EQ(s.gyro_dps.z, 32767 * row.gyro_scale);
        CHECK(std::isnan(s.t_host));  // No clock involved in pure decoding.
    }
    ImuConfig config;
    const ImuBatch b = codec::decode_imu(payload, config);
    CHECK_NEAR(b.samples[0].accel_g.x, 1.0, 0.001);
    CHECK_NEAR(b.samples[0].gyro_dps.x, 7.0, 1e-9);
    CHECK(!b.samples[0].qvar_mv.has_value());
    CHECK_EQ(b.seq, 7u);
    CHECK_EQ(b.odr_hz, 240u);
    CHECK(!b.stream_boundary);

    config.accel_fs_g = 3;
    CHECK_THROWS(codec::decode_imu(payload, config), InvalidArgument);
    config.accel_fs_g = 4;
    config.gyro_fs_dps = 125;
    CHECK_THROWS(codec::decode_imu(payload, config), InvalidArgument);
}

TEST(codec, imu_sample_timestamps_follow_the_reference_rule) {
    const std::vector<mock::RawSample> six(6);
    // Nominal spacing: 1e6 / 240 = 4166.67 us.
    ImuBatch b = codec::decode_imu(mock::imu_payload(0, 1000000, six, 0), ImuConfig{});
    CHECK_NEAR(b.sample_period_us, 1e6 / 240.0, 1e-9);
    const std::uint64_t nominal[] = {1000000, 1004167, 1008333, 1012500, 1016667, 1020833};
    for (std::size_t i = 0; i < 6; ++i) {
        CHECK_EQ(b.samples[i].t_dev_us, nominal[i]);
    }
    CHECK_EQ(b.t_dev_us, 1000000ull);

    // Measured spacing wins over odr_hz, and halves round to even:
    // 1 * 4150.5 -> 4150, 3 * 4150.5 = 12451.5 -> 12452.
    b = codec::decode_imu(mock::imu_payload(0, 1000000, six, 0, false, 240, {}, 4150.5),
                          ImuConfig{});
    CHECK_EQ(b.samples[1].t_dev_us, 1004150ull);
    CHECK_EQ(b.samples[2].t_dev_us, 1008301ull);
    CHECK_EQ(b.samples[3].t_dev_us, 1012452ull);
    CHECK_EQ(b.samples[5].t_dev_us, 1020752ull);  // 20752.5 -> 20752

    // 3200 Hz: 312.5 us steps hit a tie on every odd sample.
    b = codec::decode_imu(mock::imu_payload(0, 0, six, 0, false, 3200), ImuConfig{});
    const std::uint64_t ties[] = {0, 312, 625, 938, 1250, 1562};
    for (std::size_t i = 0; i < 6; ++i) {
        CHECK_EQ(b.samples[i].t_dev_us, ties[i]);
    }
}

TEST(codec, imu_rejects_batches_without_a_usable_period) {
    Writer batch;
    batch.varint(3, 1).varint(5, 10);  // neither odr_hz nor sample_period_us
    CHECK_THROWS(codec::decode_imu(batch.data(), ImuConfig{}), DecodeError);
    Writer negative;
    negative.varint(2, 240).f64(7, -1.0);
    CHECK_THROWS(codec::decode_imu(negative.data(), ImuConfig{}), DecodeError);
    Writer nan;
    nan.varint(2, 240).f64(7, std::nan(""));
    CHECK_THROWS(codec::decode_imu(nan.data(), ImuConfig{}), DecodeError);
}

TEST(codec, imu_orientation_decoding) {
    const std::vector<mock::RawSample> three(3);
    // Sample 0: identity. Sample 1: half turn about X. Sample 2: generic.
    const std::vector<std::int16_t> quats = {0, 0, 0, 32767, 0, 0, 16384, -16384, 8192};
    const ImuBatch b =
        codec::decode_imu(mock::imu_payload(1, 0, three, 0, false, 240, quats), ImuConfig{});
    CHECK(b.samples[0].orientation.has_value());
    CHECK_EQ(b.samples[0].orientation->w, 1.0);
    CHECK_EQ(b.samples[0].orientation->x, 0.0);
    CHECK_EQ(b.samples[1].orientation->x, 1.0);
    CHECK_EQ(b.samples[1].orientation->w, 0.0);
    const Quaternion q = *b.samples[2].orientation;
    const double x = 16384 / 32767.0;
    const double y = -16384 / 32767.0;
    const double z = 8192 / 32767.0;
    CHECK_EQ(q.x, x);
    CHECK_EQ(q.y, y);
    CHECK_EQ(q.z, z);
    CHECK_NEAR(q.w, std::sqrt(1.0 - x * x - y * y - z * z), 1e-15);
    CHECK(q.w >= 0.0);
    CHECK_NEAR(q.norm(), 1.0, 1e-12);
}

TEST(codec, imu_orientation_clamps_and_validates_length) {
    const std::vector<mock::RawSample> two(2);
    // Quantisation can push x^2+y^2+z^2 past 1; w clamps to 0, never NaN.
    const std::vector<std::int16_t> over = {-32768, 0, 0, 30000, 30000, 30000};
    ImuBatch b = codec::decode_imu(mock::imu_payload(1, 0, two, 0, false, 240, over), ImuConfig{});
    CHECK_EQ(b.samples[0].orientation->x, -32768 / 32767.0);
    CHECK_EQ(b.samples[0].orientation->w, 0.0);
    CHECK_EQ(b.samples[1].orientation->w, 0.0);

    // Disabled: empty bytes.
    b = codec::decode_imu(mock::imu_payload(1, 0, two, 0), ImuConfig{});
    CHECK(!b.samples[0].orientation.has_value());

    // Not 6 bytes per sample: no orientation for the whole batch.
    const std::vector<std::int16_t> short_quats = {1, 2, 3};
    b = codec::decode_imu(mock::imu_payload(1, 0, two, 0, false, 240, short_quats), ImuConfig{});
    CHECK(!b.samples[0].orientation.has_value());
    CHECK(!b.samples[1].orientation.has_value());
}

TEST(codec, imu_respects_protocol_size_limits) {
    const std::vector<mock::RawSample> twelve(12);
    CHECK_EQ(codec::decode_imu(mock::imu_payload(1, 0, twelve, 0), ImuConfig{}).samples.size(),
             12u);
    const std::vector<mock::RawSample> thirteen(13);
    CHECK_THROWS(codec::decode_imu(mock::imu_payload(1, 0, thirteen, 0), ImuConfig{}),
                 DecodeError);
    // Truncated payload.
    Bytes cut = mock::imu_payload(1, 0, twelve, 0);
    cut.resize(cut.size() - 3);
    CHECK_THROWS(codec::decode_imu(cut, ImuConfig{}), DecodeError);
}

// --- touch and events ------------------------------------------------------

TEST(codec, touch_decoding) {
    TouchFrame f = codec::decode_touch(mock::touch_payload(555, true, 470, {0, 120, 255, -3}, 9));
    CHECK_EQ(f.t_dev_us, 555ull);
    CHECK(f.active);
    CHECK_EQ(f.position.value_or(-1), 470 / 1000.0);
    CHECK_EQ(f.sensors.size(), 4u);
    CHECK_EQ(f.sensors[2], 255);
    CHECK_EQ(f.sensors[3], -3);
    CHECK_EQ(f.boot_id, 9ull);

    // Ends of the strip.
    CHECK_EQ(*codec::decode_touch(mock::touch_payload(0, true, 0, {}, 0)).position, 0.0);
    CHECK_EQ(*codec::decode_touch(mock::touch_payload(0, true, 1000, {}, 0)).position, 1.0);
    // No touch: position -1, or inactive with a stale position.
    CHECK(!codec::decode_touch(mock::touch_payload(0, true, -1, {}, 0)).position.has_value());
    CHECK(!codec::decode_touch(mock::touch_payload(0, false, 300, {}, 0)).position.has_value());
}

TEST(codec, event_decoding) {
    const codec::Event ack =
        codec::decode_event(mock::ack_payload(17, AckStatus::Range, "odr out of range"));
    const auto* a = std::get_if<codec::Ack>(&ack);
    CHECK(a != nullptr);
    CHECK_EQ(a->req_id, 17u);
    CHECK(a->status == AckStatus::Range);
    CHECK_EQ(a->detail, std::string("odr out of range"));

    Writer log;
    log.varint(1, 2).varint(2, 9000).str(3, "imu fifo overrun");
    Writer log_event;
    log_event.msg(2, log);
    const codec::Event le = codec::decode_event(log_event.data());
    const auto* l = std::get_if<LogMessage>(&le);
    CHECK(l != nullptr);
    CHECK(l->level == LogLevel::Warning);
    CHECK_EQ(l->t_ms, 9000ull);
    CHECK_EQ(l->text, std::string("imu fifo overrun"));

    Writer applied;
    applied.varint(1, 1).varint(2, 12).varint(3, 4).varint(4, 2).varint(5, 33);
    Writer applied_event;
    applied_event.msg(3, applied);
    const codec::Event pe = codec::decode_event(applied_event.data());
    const auto* p = std::get_if<codec::ProfileApplied>(&pe);
    CHECK(p != nullptr);
    CHECK(p->profile == Profile::Realtime);
    CHECK_EQ(p->ci_actual, 12u);
    CHECK_EQ(p->latency_actual, 4u);
    CHECK_EQ(p->req_id, 33u);

    Writer reply;
    reply.varint(1, 5).varint(2, 1000).varint(3, 1030).varint(4, 0xffffffffffffffffull);
    Writer reply_event;
    reply_event.msg(4, reply);
    const codec::Event te = codec::decode_event(reply_event.data());
    const auto* t = std::get_if<codec::TimeReply>(&te);
    CHECK(t != nullptr);
    CHECK_EQ(t->t_dev_us, 1000ull);
    CHECK_EQ(t->t_dev_tx_us, 1030ull);
    CHECK_EQ(t->boot_id, 0xffffffffffffffffull);

    // An event kind from a later protocol revision is not an error.
    Writer future;
    future.msg(9, Writer{});
    CHECK(std::holds_alternative<std::monostate>(codec::decode_event(future.data())));
    CHECK(std::holds_alternative<std::monostate>(codec::decode_event(Bytes{})));

    CHECK_THROWS(codec::decode_event(Bytes{0x0a, 0x05, 0x08}), DecodeError);
}

// --- commands --------------------------------------------------------------

TEST(codec, command_wire_format) {
    // Checked with the independent wire reader, field by field.
    CHECK_EQ(pbwire::hex(codec::encode_command(1, codec::StartStream{})),
             std::string("08011200"));
    CHECK_EQ(pbwire::hex(codec::encode_command(300, codec::StopStream{})),
             std::string("08ac021a00"));
    CHECK_EQ(pbwire::hex(codec::encode_command(2, codec::GetDeviceStatus{})),
             std::string("08022a00"));
    CHECK_EQ(pbwire::hex(codec::encode_command(3, codec::GetDeviceTime{})),
             std::string("08034200"));

    ImuConfig config;
    config.odr_hz = 480;
    config.accel_fs_g = 8;
    config.gyro_fs_dps = 1000;
    config.batch_size = 6;
    config.orientation = true;
    auto top = pbwire::parse(codec::encode_command(9, codec::SetImuConfig{config}));
    CHECK_EQ(need(top, 1).value, 9ull);
    auto body = pbwire::parse(need(top, 4).body);
    CHECK_EQ(need(body, 1).value, 480ull);
    CHECK_EQ(need(body, 2).value, 8ull);
    CHECK_EQ(need(body, 3).value, 1000ull);
    CHECK_EQ(need(body, 4).value, 6ull);
    CHECK_EQ(need(body, 5).value, 1ull);

    CustomProfile custom;
    custom.batch_size = 4;
    custom.ci_min = 24;
    custom.ci_max = 40;
    custom.latency = 2;
    custom.phy = 1;
    custom.on_tx_full = 1;
    custom.buffer_ms = 500;
    custom.motion_gate_dps = 5;
    top = pbwire::parse(
        codec::encode_command(10, codec::SetStreamProfile{Profile::Custom, custom}));
    body = pbwire::parse(need(top, 6).body);
    CHECK_EQ(need(body, 1).value, 4ull);
    const auto c = pbwire::parse(need(body, 2).body);
    CHECK_EQ(need(c, 1).value, 4ull);
    CHECK_EQ(need(c, 2).value, 24ull);
    CHECK_EQ(need(c, 3).value, 40ull);
    CHECK_EQ(need(c, 4).value, 2ull);
    CHECK_EQ(need(c, 5).value, 1ull);
    CHECK_EQ(need(c, 6).value, 1ull);
    CHECK_EQ(need(c, 7).value, 500ull);
    CHECK_EQ(need(c, 8).value, 5ull);

    // A plain profile carries no custom block.
    top = pbwire::parse(
        codec::encode_command(11, codec::SetStreamProfile{Profile::Record, std::nullopt}));
    body = pbwire::parse(need(top, 6).body);
    CHECK_EQ(need(body, 1).value, 2ull);
    CHECK(pbwire::find(body, 2) == nullptr);

    top = pbwire::parse(codec::encode_command(12, codec::SetDeviceName{"Ring-\xe6\x88\x92"}));
    body = pbwire::parse(need(top, 7).body);
    CHECK_EQ(std::string(need(body, 1).body.begin(), need(body, 1).body.end()),
             std::string("Ring-\xe6\x88\x92"));

    top = pbwire::parse(codec::encode_command(13, codec::PowerCommand{PowerAction::RebootHard}));
    CHECK_EQ(need(pbwire::parse(need(top, 9).body), 1).value, 3ull);

    PowerPolicy policy;
    policy.idle_timeout_s = 900;
    policy.wake_on_motion = false;
    top = pbwire::parse(codec::encode_command(14, codec::SetPowerPolicy{policy}));
    body = pbwire::parse(need(top, 10).body);
    CHECK_EQ(need(body, 1).value, 900ull);
    CHECK_EQ(need(body, 2).value, 1ull);
    CHECK(pbwire::find(body, 3) == nullptr);  // proto3 omits false
    CHECK_EQ(need(body, 4).value, 1ull);

    TouchConfig touch;
    touch.enter_threshold = 200;
    top = pbwire::parse(codec::encode_command(15, codec::SetTouchConfig{touch}));
    body = pbwire::parse(need(top, 11).body);
    CHECK_EQ(need(body, 1).value, 200ull);
    CHECK_EQ(need(body, 5).value, 3ull);
    // Empty per-electrode lists are not sent: the ring keeps its values.
    CHECK(pbwire::find(body, 6) == nullptr);
    CHECK(pbwire::find(body, 7) == nullptr);

    touch.sensitivity = 1;
    touch.electrode_sensitivity_offset = {-1, 0, 1, 0, 0, 2};
    touch.electrode_gain_pct = {222, 100, 100, 100, 100, 25};
    top = pbwire::parse(codec::encode_command(16, codec::SetTouchConfig{touch}));
    body = pbwire::parse(need(top, 11).body);
    // Packed: zigzag varints for the offsets, plain varints for the gains.
    CHECK(need(body, 6).body == Bytes({0x01, 0x00, 0x02, 0x00, 0x00, 0x04}));
    CHECK(need(body, 7).body == Bytes({0xde, 0x01, 100, 100, 100, 100, 25}));

    top = pbwire::parse(codec::encode_command(17, codec::RecalibrateTouch{}));
    CHECK_EQ(need(top, 1).value, 17ull);
    CHECK_EQ(need(top, 12).wire, 2u);
    CHECK(need(top, 12).body.empty());
}

TEST(codec, command_round_trip) {
    ImuConfig imu;
    imu.odr_hz = 120;
    imu.orientation = true;
    CustomProfile custom;
    custom.latency = 3;
    PowerPolicy policy;
    policy.idle_timeout_s = 0;
    policy.wake_on_touch = false;
    TouchConfig touch;
    touch.sensitivity = 1;
    touch.electrode_sensitivity_offset = {-1, 0, 1, 0, 0, 2};
    touch.electrode_gain_pct = {25, 100, 100, 100, 100, 400};
    const std::vector<codec::Command> commands = {
        codec::StartStream{},
        codec::StopStream{},
        codec::SetImuConfig{imu},
        codec::GetDeviceStatus{},
        codec::SetStreamProfile{Profile::Custom, custom},
        codec::SetStreamProfile{Profile::Idle, std::nullopt},
        codec::SetDeviceName{"abcdefghijklmnopqrstuvwxyz"},  // 26 bytes, the maximum
        codec::GetDeviceTime{},
        codec::PowerCommand{PowerAction::Ship},
        codec::SetPowerPolicy{policy},
        codec::SetTouchConfig{touch},
        codec::RecalibrateTouch{},
    };
    std::uint32_t req_id = 0xfffffff0u;
    for (const codec::Command& command : commands) {
        ++req_id;
        const codec::DecodedCommand back =
            codec::decode_command(codec::encode_command(req_id, command));
        CHECK_EQ(back.req_id, req_id);
        CHECK_EQ(back.command.index(), command.index());
        CHECK_EQ(std::string(codec::command_name(back.command)),
                 std::string(codec::command_name(command)));
    }
    auto back = codec::decode_command(codec::encode_command(1, commands[2]));
    CHECK(std::get<codec::SetImuConfig>(back.command).config == imu);
    back = codec::decode_command(codec::encode_command(1, commands[4]));
    CHECK(std::get<codec::SetStreamProfile>(back.command).profile == Profile::Custom);
    CHECK(*std::get<codec::SetStreamProfile>(back.command).custom == custom);
    back = codec::decode_command(codec::encode_command(1, commands[5]));
    CHECK(!std::get<codec::SetStreamProfile>(back.command).custom.has_value());
    back = codec::decode_command(codec::encode_command(1, commands[6]));
    CHECK_EQ(std::get<codec::SetDeviceName>(back.command).name,
             std::string("abcdefghijklmnopqrstuvwxyz"));
    back = codec::decode_command(codec::encode_command(1, commands[8]));
    CHECK(std::get<codec::PowerCommand>(back.command).action == PowerAction::Ship);
    back = codec::decode_command(codec::encode_command(1, commands[9]));
    CHECK_EQ(std::get<codec::SetPowerPolicy>(back.command).policy.idle_timeout_s, 0u);
    CHECK(!std::get<codec::SetPowerPolicy>(back.command).policy.wake_on_touch);
    CHECK(std::get<codec::SetPowerPolicy>(back.command).policy.wake_on_motion);
    back = codec::decode_command(codec::encode_command(1, commands[10]));
    CHECK(std::get<codec::SetTouchConfig>(back.command).config == touch);

    CHECK_THROWS(codec::encode_command(1, codec::Command{}), InvalidArgument);
    CHECK_THROWS(codec::encode_command(1, codec::SetDeviceName{std::string(27, 'x')}),
                 InvalidArgument);
    // Per-electrode lists the wire format cannot hold.
    TouchConfig wide;
    wide.electrode_gain_pct.assign(7, 100);
    CHECK_THROWS(codec::encode_command(1, codec::SetTouchConfig{wide}), InvalidArgument);
    wide = TouchConfig{};
    wide.electrode_sensitivity_offset.assign(7, 0);
    CHECK_THROWS(codec::encode_command(1, codec::SetTouchConfig{wide}), InvalidArgument);
    wide.electrode_sensitivity_offset = {128};
    CHECK_THROWS(codec::encode_command(1, codec::SetTouchConfig{wide}), InvalidArgument);
    wide.electrode_sensitivity_offset = {-129};
    CHECK_THROWS(codec::encode_command(1, codec::SetTouchConfig{wide}), InvalidArgument);
    wide = TouchConfig{};
    wide.electrode_gain_pct = {65536};
    CHECK_THROWS(codec::encode_command(1, codec::SetTouchConfig{wide}), InvalidArgument);
    // What fits is carried as given; range rules are the session's and the ring's.
    wide.electrode_gain_pct = {65535, 0};
    wide.electrode_sensitivity_offset = {-128, 127, 0};
    back = codec::decode_command(codec::encode_command(1, codec::SetTouchConfig{wide}));
    CHECK(std::get<codec::SetTouchConfig>(back.command).config == wide);
    // A command kind from a later revision decodes to "unknown".
    Writer future;
    future.varint(1, 4).msg(40, Writer{});
    CHECK(std::holds_alternative<std::monostate>(codec::decode_command(future.data()).command));
}

// --- Qvar ------------------------------------------------------------------

TEST(codec, imu_decodes_qvar_only_for_a_ring_that_has_it) {
    std::vector<mock::RawSample> samples(6);
    const std::int32_t raw[] = {156, -78, 1, 32767, -32768, 0};
    for (std::size_t i = 0; i < samples.size(); ++i) {
        samples[i].ax = 100;
        samples[i].qvar = raw[i];
    }
    const Bytes payload = mock::imu_payload(3, 1000000, samples, 0);
    const ImuBatch with = codec::decode_imu(payload, ImuConfig{}, true);
    CHECK_EQ(with.samples.size(), 6u);
    for (std::size_t i = 0; i < samples.size(); ++i) {
        CHECK(with.samples[i].qvar_mv.has_value());
        // Exactly raw / 78 in double arithmetic, as the reference does.
        CHECK_EQ(*with.samples[i].qvar_mv, raw[i] / 78.0);
        CHECK_EQ(with.samples[i].accel_g.x, 100 * 0.000122);
    }
    CHECK_EQ(*with.samples[0].qvar_mv, 2.0);
    CHECK_EQ(*with.samples[1].qvar_mv, -1.0);
    CHECK_EQ(codec::qvar_lsb_per_mv, 78.0);

    // Without the capability the field is not reported, whatever the bytes say.
    const ImuBatch without = codec::decode_imu(payload, ImuConfig{});
    for (const ImuSample& s : without.samples) {
        CHECK(!s.qvar_mv.has_value());
    }
    CHECK(!codec::decode_imu(payload.data(), payload.size(), ImuConfig{}).samples[0].qvar_mv);

    // The full sint32 range of the wire field decodes.
    std::vector<mock::RawSample> wide(2);
    wide[0].qvar = 2147483647;
    wide[1].qvar = -2147483647 - 1;
    const ImuBatch limits = codec::decode_imu(mock::imu_payload(4, 0, wide, 0), ImuConfig{}, true);
    CHECK_EQ(*limits.samples[0].qvar_mv, 2147483647.0 / 78.0);
    CHECK_EQ(*limits.samples[1].qvar_mv, -2147483648.0 / 78.0);
}

// --- stamping --------------------------------------------------------------

TEST(codec, stamp_fills_host_times_and_feeds_the_clock) {
    DeviceClock clock(1000.0);  // wall = monotonic + 1000
    const std::vector<mock::RawSample> two(2);
    ImuBatch b = codec::decode_imu(mock::imu_payload(1, 2000000, two, 0x1), ImuConfig{});
    CHECK(codec::stamp(b, clock, 102.02));
    CHECK_EQ(clock.boot_id(), 0x1ull);
    CHECK_EQ(b.calibration_id, 0u);
    CHECK_EQ(*b.t_arrival_mono, 102.02);
    CHECK_NEAR(*b.t_arrival_host, 1102.02, 1e-9);
    // Passive estimate: the newest sample is taken to have arrived just now.
    CHECK_NEAR(b.samples[1].t_host, 1102.02, 1e-6);
    CHECK_NEAR(b.samples[1].t_host - b.samples[0].t_host, 0.004167, 1e-6);
    CHECK_EQ(b.t_host, b.samples[0].t_host);
    CHECK(!b.stream_boundary);

    ImuBatch forced = codec::decode_imu(mock::imu_payload(2, 2010000, two, 0x1), ImuConfig{});
    CHECK(codec::stamp(forced, clock, 102.03, true));
    CHECK(forced.stream_boundary);

    TouchFrame f = codec::decode_touch(mock::touch_payload(2020000, true, 500, {}, 0x1));
    CHECK(codec::stamp(f, clock, 102.04));
    CHECK(f.t_host > forced.samples[1].t_host);
    CHECK_EQ(*f.t_arrival_mono, 102.04);

    // A new boot retires the old one; its late packets are refused.
    ImuBatch next = codec::decode_imu(mock::imu_payload(0, 5000, two, 0x2, true), ImuConfig{});
    CHECK(codec::stamp(next, clock, 103.0));
    CHECK_EQ(clock.boot_id(), 0x2ull);
    ImuBatch late = codec::decode_imu(mock::imu_payload(3, 2030000, two, 0x1), ImuConfig{});
    CHECK(!codec::stamp(late, clock, 103.1));
    TouchFrame late_touch = codec::decode_touch(mock::touch_payload(2040000, false, -1, {}, 0x1));
    CHECK(!codec::stamp(late_touch, clock, 103.2));
}

TEST(codec, stamp_uses_an_active_calibration) {
    DeviceClock clock(0.0);
    clock.set_boot(1);
    ClockProbe probe;
    probe.boot_id = 1;
    probe.d2 = 1000000;
    probe.d3 = 1200000;
    probe.h0 = 100.0 + 1.0 - 0.005;
    probe.h1 = 100.0 + 1.2 + 0.005;
    const ClockSync sync = clock.calibrate({probe});
    const std::vector<mock::RawSample> one(1);
    ImuBatch b = codec::decode_imu(mock::imu_payload(0, 2000000, one, 1, true), ImuConfig{});
    CHECK(codec::stamp(b, clock, 102.02));
    // The boundary keeps the calibration; the late arrival does not move it.
    CHECK(clock.calibration().has_value());
    CHECK_EQ(b.calibration_id, sync.calibration_id);
    CHECK_NEAR(b.t_host, 102.0, 1e-9);
    CHECK_EQ(*b.t_arrival_mono, 102.02);
}

// --- dump format -----------------------------------------------------------

TEST(codec, dump_line_format) {
    ImuConfig config;  // 4 g, 2000 dps
    std::string out;
    std::string error;
    const std::vector<std::int16_t> quats = {0, 0, 0, 16384, -16384, 8192};
    const Bytes imu = mock::imu_payload(
        41, 1000000, {{8197, -1, 0, 100, -100, 3}, {1, 2, 3, 4, 5, 6}}, 7, false, 240, quats);
    CHECK(synosdk_dump::dump_line("imu " + pbwire::hex(imu), config, out, error));
    CHECK_EQ(out, std::string(
                      "{\"ch\":\"imu\",\"seq\":41,\"i\":0,\"t_dev_us\":1000000,"
                      "\"a\":[1.000034,-0.000122,0.000000],\"g\":[7.000000,-7.000000,0.210000],"
                      "\"q\":[1.000000,0.000000,0.000000,0.000000],\"qvar_mv\":0.000000}\n"
                      "{\"ch\":\"imu\",\"seq\":41,\"i\":1,\"t_dev_us\":1004167,"
                      "\"a\":[0.000122,0.000244,0.000366],\"g\":[0.280000,0.350000,0.420000],"
                      "\"q\":[0.661412,0.500015,-0.500015,0.250008],\"qvar_mv\":0.000000}\n"));

    const Bytes plain = mock::imu_payload(5, 10, {{0, 0, 8197, 0, 0, 0}}, 0);
    CHECK(synosdk_dump::dump_line("imu\t" + pbwire::hex(plain) + "\r", config, out, error));
    CHECK_EQ(out, std::string("{\"ch\":\"imu\",\"seq\":5,\"i\":0,\"t_dev_us\":10,"
                              "\"a\":[0.000000,0.000000,1.000034],"
                              "\"g\":[0.000000,0.000000,0.000000],\"q\":null,"
                              "\"qvar_mv\":0.000000}\n"));

    // The tool prints Qvar for every sample: it has no capabilities to consult.
    const Bytes qvar = mock::imu_payload(6, 20, {{0, 0, 0, 0, 0, 0, -39}, {0, 0, 0, 0, 0, 0, 1}}, 0);
    CHECK(synosdk_dump::dump_line("imu " + pbwire::hex(qvar), config, out, error));
    CHECK_EQ(out, std::string("{\"ch\":\"imu\",\"seq\":6,\"i\":0,\"t_dev_us\":20,"
                              "\"a\":[0.000000,0.000000,0.000000],"
                              "\"g\":[0.000000,0.000000,0.000000],\"q\":null,"
                              "\"qvar_mv\":-0.500000}\n"
                              "{\"ch\":\"imu\",\"seq\":6,\"i\":1,\"t_dev_us\":4187,"
                              "\"a\":[0.000000,0.000000,0.000000],"
                              "\"g\":[0.000000,0.000000,0.000000],\"q\":null,"
                              "\"qvar_mv\":0.012821}\n"));

    const Bytes touch = mock::touch_payload(1234900, true, 470, {0, 120, 255, 80, 0, -2}, 1);
    CHECK(synosdk_dump::dump_line("touch " + pbwire::hex(touch), config, out, error));
    CHECK_EQ(out, std::string("{\"ch\":\"touch\",\"t_dev_us\":1234900,\"active\":true,"
                              "\"position\":0.470000,\"sensors\":[0,120,255,80,0,-2]}\n"));
    const Bytes idle = mock::touch_payload(99, false, -1, {}, 0);
    CHECK(synosdk_dump::dump_line("touch " + pbwire::hex(idle), config, out, error));
    CHECK_EQ(out, std::string("{\"ch\":\"touch\",\"t_dev_us\":99,\"active\":false,"
                              "\"position\":null,\"sensors\":[]}\n"));

    // Comments and blank lines are skipped; bad lines are reported.
    CHECK(synosdk_dump::dump_line("# comment", config, out, error));
    CHECK(out.empty());
    CHECK(synosdk_dump::dump_line("   ", config, out, error));
    CHECK(out.empty());
    CHECK(!synosdk_dump::dump_line("imu 0g", config, out, error));
    CHECK(!synosdk_dump::dump_line("imu abc", config, out, error));
    CHECK(!synosdk_dump::dump_line("status 00", config, out, error));
    CHECK(!synosdk_dump::dump_line("imu 0a", config, out, error));  // truncated message
}
