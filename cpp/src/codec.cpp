// SPDX-License-Identifier: Apache-2.0
//
// Protocol bytes <-> SDK types. This is the only translation unit that sees
// nanopb or the generated message structs.
#include "synosdk/codec.hpp"

#include <cmath>
#include <cstring>
#include <type_traits>

#include "pb_decode.h"
#include "pb_encode.h"
#include "synoring.pb.h"
#include "synosdk/version.hpp"

// Per-sample timestamps and the orientation scalar must come out bit-for-bit
// the same as in the reference implementation, so no fused multiply-add here.
// (GCC ignores the pragma; the build passes -ffp-contract=off as well.)
#if defined(__clang__)
#pragma STDC FP_CONTRACT OFF
#endif

namespace synosdk {
namespace codec {
namespace {

// The version constants in version.hpp are written by hand; the generated
// code carries the value from proto/synoring.proto. They must agree.
static_assert(static_cast<std::uint32_t>(synoring_ProtocolVersion_PROTO_VERSION) ==
                  protocol_version_number,
              "version.hpp does not match PROTO_VERSION in proto/synoring.proto");
static_assert(protocol_version_min <= protocol_version_number &&
                  protocol_version_number <= protocol_version_max,
              "the SDK must accept the protocol version it is built for");

// nanopb stores an enum it does not know as-is. Reading such an object through
// its C enum type is undefined in C++, so enum fields are read as integers.
template <typename E>
std::uint32_t enum_value(const E& field) noexcept {
    std::underlying_type_t<E> raw;
    std::memcpy(&raw, &field, sizeof(raw));
    return static_cast<std::uint32_t>(raw);
}

template <typename E, typename W>
E to_enum(const W& field) noexcept {
    return static_cast<E>(enum_value(field));
}

template <typename T>
T decode_message(const pb_msgdesc_t* fields, const std::uint8_t* data, std::size_t size,
                 const char* what) {
    static const std::uint8_t empty = 0;
    T message{};
    pb_istream_t stream = pb_istream_from_buffer(data != nullptr ? data : &empty, size);
    if (!pb_decode(&stream, fields, &message)) {
        throw DecodeError(std::string("Malformed ") + what + " payload (" +
                          std::to_string(size) + " bytes): " + PB_GET_ERROR(&stream));
    }
    return message;
}

template <typename T, std::size_t N>
std::vector<std::uint32_t> to_vector(const T (&values)[N], pb_size_t count) {
    std::vector<std::uint32_t> out;
    const std::size_t n = count < N ? count : N;
    out.reserve(n);
    for (std::size_t i = 0; i < n; ++i) {
        out.push_back(static_cast<std::uint32_t>(values[i]));
    }
    return out;
}

SensorInfo sensor_from(const synoring_SensorInfo& s) {
    SensorInfo out;
    out.model = s.model;
    out.id = s.id;
    out.present = s.present;
    out.electrodes = s.electrodes;
    return out;
}

TouchConfig touch_config_from(const synoring_TouchConfig& c) {
    TouchConfig out;
    out.enter_threshold = c.enter_threshold;
    out.hold_threshold = c.hold_threshold;
    out.noise_floor = c.noise_floor;
    out.release_ms = c.release_ms;
    out.sensitivity = c.sensitivity;
    const std::size_t capacity =
        sizeof(c.electrode_sensitivity_offset) / sizeof(c.electrode_sensitivity_offset[0]);
    const std::size_t count = c.electrode_sensitivity_offset_count < capacity
                                  ? c.electrode_sensitivity_offset_count
                                  : capacity;
    out.electrode_sensitivity_offset.assign(c.electrode_sensitivity_offset,
                                            c.electrode_sensitivity_offset + count);
    out.electrode_gain_pct = to_vector(c.electrode_gain_pct, c.electrode_gain_pct_count);
    return out;
}

// The per-electrode lists of a request. nanopb stores them in fixed arrays of
// narrow integers, so anything that does not fit is refused here.
void fill_electrodes(synoring_TouchConfig& p, const TouchConfig& config) {
    const std::vector<std::int32_t>& offsets = config.electrode_sensitivity_offset;
    const std::vector<std::uint32_t>& gains = config.electrode_gain_pct;
    const std::size_t max_offsets =
        sizeof(p.electrode_sensitivity_offset) / sizeof(p.electrode_sensitivity_offset[0]);
    const std::size_t max_gains = sizeof(p.electrode_gain_pct) / sizeof(p.electrode_gain_pct[0]);
    if (offsets.size() > max_offsets || gains.size() > max_gains) {
        throw InvalidArgument("A per-electrode touch list is longer than the protocol allows (" +
                              std::to_string(max_gains) + " entries)");
    }
    p.electrode_sensitivity_offset_count = static_cast<pb_size_t>(offsets.size());
    for (std::size_t i = 0; i < offsets.size(); ++i) {
        if (offsets[i] < -128 || offsets[i] > 127) {
            throw InvalidArgument("electrode_sensitivity_offset value " +
                                  std::to_string(offsets[i]) + " does not fit the protocol");
        }
        p.electrode_sensitivity_offset[i] = static_cast<std::int8_t>(offsets[i]);
    }
    p.electrode_gain_pct_count = static_cast<pb_size_t>(gains.size());
    for (std::size_t i = 0; i < gains.size(); ++i) {
        if (gains[i] > 65535) {
            throw InvalidArgument("electrode_gain_pct value " + std::to_string(gains[i]) +
                                  " does not fit the protocol");
        }
        p.electrode_gain_pct[i] = static_cast<std::uint16_t>(gains[i]);
    }
}

diagnostics::PowerCheckpoint checkpoint_from(const synoring_PowerCheckpoint& c) {
    diagnostics::PowerCheckpoint out;
    out.boot_id = c.boot_id;
    out.checkpoint_seq = c.checkpoint_seq;
    out.t_dev_us = c.t_dev_us;
    out.kind = to_enum<diagnostics::PowerCheckpointKind>(c.kind);
    out.power_action = to_enum<diagnostics::DiagnosticPowerAction>(c.power_action);
    out.action_outcome = to_enum<diagnostics::PowerActionOutcome>(c.action_outcome);
    out.action_error = c.action_error;
    out.source = to_enum<diagnostics::PowerCheckpointSource>(c.source);
    return out;
}

diagnostics::BootDiagnostics boot_from(const synoring_BootDiagnostics& b) {
    diagnostics::BootDiagnostics out;
    out.resetreas_raw = b.resetreas_raw;
    out.resetreas_valid = b.resetreas_valid;
    out.gpio_latch_p0 = b.gpio_latch_p0;
    out.gpio_latch_p1 = b.gpio_latch_p1;
    out.gpio_latch_valid_mask = b.gpio_latch_valid_mask;
    out.capture_stage = to_enum<diagnostics::BootCaptureStage>(b.capture_stage);
    if (b.has_previous_checkpoint) {
        out.previous_checkpoint = checkpoint_from(b.previous_checkpoint);
    }
    return out;
}

diagnostics::PowerDiagnostics power_diagnostics_from(const synoring_PowerDiagnostics& d) {
    diagnostics::PowerDiagnostics out;
    out.schema_version = d.schema_version;
    out.sample_seq = d.sample_seq;
    out.t_dev_us = d.t_dev_us;
    out.raw_presence = to_enum<diagnostics::PowerRawPresence>(d.raw_presence);
    // Keep malformed input visible: an empty FULL sample stays an empty
    // vector and a non-empty OMITTED one keeps its bytes. contract_errors()
    // reports both.
    if (d.raw_registers.size > 0 || out.raw_presence == diagnostics::PowerRawPresence::Full) {
        out.raw_registers = std::vector<std::uint8_t>(
            d.raw_registers.bytes, d.raw_registers.bytes + d.raw_registers.size);
    }
    out.register_valid_mask = d.register_valid_mask;
    out.io_error = d.io_error;
    out.io_error_count = d.io_error_count;
    out.flags_since_boot = d.flags_since_boot;
    out.history_complete = d.history_complete;
    out.input_state = to_enum<diagnostics::PowerInputState>(d.input_state);
    out.charge_state = to_enum<diagnostics::PowerChargeState>(d.charge_state);
    out.reason_mask = d.reason_mask;
    out.transition_seq = d.transition_seq;
    if (d.has_boot) {
        out.boot = boot_from(d.boot);
    }
    out.t_dev_end_us = d.t_dev_end_us;
    return out;
}

// Python's round(): to nearest, halves to even. std::nearbyint follows the
// current rounding mode, which the SDK never changes from the default.
std::int64_t round_half_even(double value) {
    return static_cast<std::int64_t>(std::nearbyint(value));
}

void copy_name(char* dest, std::size_t capacity, const std::string& value, const char* what) {
    if (value.size() >= capacity) {
        throw InvalidArgument(std::string(what) + " is longer than the protocol allows (" +
                              std::to_string(capacity - 1) + " bytes)");
    }
    std::memcpy(dest, value.data(), value.size());
    dest[value.size()] = '\0';
}

}  // namespace

const char* command_name(const Command& command) noexcept {
    struct Name {
        const char* operator()(const std::monostate&) const { return "unknown"; }
        const char* operator()(const StartStream&) const { return "start_stream"; }
        const char* operator()(const StopStream&) const { return "stop_stream"; }
        const char* operator()(const SetImuConfig&) const { return "set_imu_config"; }
        const char* operator()(const GetDeviceStatus&) const { return "get_device_status"; }
        const char* operator()(const SetStreamProfile&) const { return "set_stream_profile"; }
        const char* operator()(const SetDeviceName&) const { return "set_device_name"; }
        const char* operator()(const GetDeviceTime&) const { return "get_device_time"; }
        const char* operator()(const PowerCommand&) const { return "power"; }
        const char* operator()(const SetPowerPolicy&) const { return "set_power_policy"; }
        const char* operator()(const SetTouchConfig&) const { return "set_touch_config"; }
        const char* operator()(const RecalibrateTouch&) const { return "recalibrate_touch"; }
    };
    return std::visit(Name{}, command);
}

double accel_scale_g(std::uint32_t accel_fs_g) {
    switch (accel_fs_g) {
        case 2: return 0.000061;
        case 4: return 0.000122;
        case 8: return 0.000244;
        case 16: return 0.000488;
        default:
            throw InvalidArgument("No accelerometer scale for full scale " +
                                  std::to_string(accel_fs_g) + " g");
    }
}

double gyro_scale_dps(std::uint32_t gyro_fs_dps) {
    switch (gyro_fs_dps) {
        case 250: return 0.00875;
        case 500: return 0.0175;
        case 1000: return 0.035;
        case 2000: return 0.07;
        default:
            throw InvalidArgument("No gyroscope scale for full scale " +
                                  std::to_string(gyro_fs_dps) + " dps");
    }
}

DeviceInfo decode_info(const std::uint8_t* data, std::size_t size, const std::string& address) {
    const auto p = decode_message<synoring_DeviceInfo>(synoring_DeviceInfo_fields, data, size,
                                                       "DeviceInfo");
    DeviceInfo info;
    info.serial = p.serial;
    info.model = p.model;
    info.hw_revision = p.hw_revision;
    info.fw_version = p.fw_version;
    info.proto_version = p.proto_version;
    info.address = address;
    info.name = p.name;
    info.imu = sensor_from(p.imu);
    info.touch = sensor_from(p.touch);
    const synoring_Capabilities& c = p.caps;
    Capabilities& caps = info.capabilities;
    caps.odr_hz = to_vector(c.odr_hz, c.odr_hz_count);
    caps.accel_fs_g = to_vector(c.accel_fs_g, c.accel_fs_g_count);
    caps.gyro_fs_dps = to_vector(c.gyro_fs_dps, c.gyro_fs_dps_count);
    caps.batch_min = c.batch_min;
    caps.batch_max = c.batch_max;
    const std::size_t profile_count =
        c.profiles_count < (sizeof(c.profiles) / sizeof(c.profiles[0]))
            ? c.profiles_count
            : (sizeof(c.profiles) / sizeof(c.profiles[0]));
    for (std::size_t i = 0; i < profile_count; ++i) {
        caps.profiles.push_back(to_enum<Profile>(c.profiles[i]));
    }
    caps.ota = c.ota;
    caps.hard_reset_on_battery = c.hard_reset_on_battery;
    caps.ship_on_battery = c.ship_on_battery;
    caps.orientation = c.orientation;
    caps.orientation_max_hz = c.orientation_max_hz;
    caps.qvar = c.qvar;
    info.boot_id = p.boot_id;
    return info;
}

DeviceStatus decode_status(const std::uint8_t* data, std::size_t size) {
    const auto p = decode_message<synoring_DeviceStatus>(synoring_DeviceStatus_fields, data, size,
                                                         "DeviceStatus");
    DeviceStatus status;
    const synoring_SupplyMonitor& m = p.supply_monitor;
    Battery& battery = status.battery;
    if (p.battery_pct != 0) battery.percent = static_cast<int>(p.battery_pct);
    battery.charging = p.charging;
    battery.vin_present = p.vin_present;
    battery.charge_done = p.charge_done;
    if (m.low || m.supply_valid || m.pmic_valid) {
        battery.low = m.low;
    }
    if (m.supply_valid) {
        battery.supply_mv = m.supply_mv;
    }
    if (m.pmic_valid) {
        battery.pmic_uvlo = m.pmic_uvlo;
    }
    battery.warning_sources = m.warning_sources;
    status.uptime = std::chrono::milliseconds(static_cast<std::int64_t>(p.uptime_ms));
    status.streaming = p.streaming;
    status.imu_config.odr_hz = p.odr_hz;
    status.imu_config.accel_fs_g = p.accel_fs_g;
    status.imu_config.gyro_fs_dps = p.gyro_fs_dps;
    status.imu_config.batch_size = p.batch_size;
    status.imu_config.orientation = p.orientation;
    status.profile = to_enum<Profile>(p.profile);
    status.link.conn_interval_ms = static_cast<double>(p.conn_interval_us) / 1000.0;
    status.link.latency = p.conn_latency;
    status.link.phy = p.phy;
    status.power.wake_reason = to_enum<WakeReason>(p.power.wake_reason);
    if (p.power.has_last_off) {
        status.power.last_off_reason = to_enum<PowerAction>(p.power.last_off_reason);
    }
    status.drops = p.drops;
    if (p.has_touch_config) {
        status.touch_config = touch_config_from(p.touch_config);
    }
    status.boot_id = p.boot_id;
    status.fw_version = p.fw_version;
    if (p.has_power_diagnostics) {
        status.power_diagnostics = power_diagnostics_from(p.power_diagnostics);
    }
    return status;
}

ImuBatch decode_imu(const std::uint8_t* data, std::size_t size, const ImuConfig& config,
                    bool qvar) {
    const auto p =
        decode_message<synoring_ImuBatch>(synoring_ImuBatch_fields, data, size, "ImuBatch");
    const double accel_scale = accel_scale_g(config.accel_fs_g);
    const double gyro_scale = gyro_scale_dps(config.gyro_fs_dps);

    double period = p.sample_period_us;
    if (period == 0.0) {
        if (p.odr_hz == 0) {
            throw DecodeError("ImuBatch carries neither sample_period_us nor odr_hz");
        }
        period = 1e6 / static_cast<double>(p.odr_hz);
    }
    if (!std::isfinite(period) || period < 0.0) {
        throw DecodeError("ImuBatch.sample_period_us is negative or not finite");
    }

    const std::size_t count = p.samples_count;
    const bool has_orientation = count > 0 && p.orientation.size == 6 * count;

    ImuBatch batch;
    batch.t_dev_us = p.t_dev_us;
    batch.seq = p.seq;
    batch.odr_hz = p.odr_hz;
    batch.stream_boundary = p.stream_boundary;
    batch.sample_period_us = period;
    batch.boot_id = p.boot_id;
    batch.samples.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        const synoring_ImuSample& s = p.samples[i];
        ImuSample sample;
        const double step = static_cast<double>(i) * period;
        sample.t_dev_us = static_cast<std::uint64_t>(static_cast<std::int64_t>(p.t_dev_us) +
                                                     round_half_even(step));
        sample.accel_g = {static_cast<double>(s.ax) * accel_scale,
                          static_cast<double>(s.ay) * accel_scale,
                          static_cast<double>(s.az) * accel_scale};
        sample.gyro_dps = {static_cast<double>(s.gx) * gyro_scale,
                           static_cast<double>(s.gy) * gyro_scale,
                           static_cast<double>(s.gz) * gyro_scale};
        if (has_orientation) {
            const pb_byte_t* b = p.orientation.bytes + 6 * i;
            const auto component = [b](std::size_t k) {
                const std::uint16_t raw = static_cast<std::uint16_t>(
                    static_cast<std::uint16_t>(b[2 * k]) |
                    static_cast<std::uint16_t>(static_cast<std::uint16_t>(b[2 * k + 1]) << 8));
                std::int16_t value;
                std::memcpy(&value, &raw, sizeof(value));
                return static_cast<double>(value) / 32767.0;
            };
            Quaternion q;
            q.x = component(0);
            q.y = component(1);
            q.z = component(2);
            // One operation per statement, left to right: ((1 - xx) - yy) - zz.
            const double xx = q.x * q.x;
            const double yy = q.y * q.y;
            const double zz = q.z * q.z;
            double rest = 1.0 - xx;
            rest = rest - yy;
            rest = rest - zz;
            q.w = std::sqrt(rest > 0.0 ? rest : 0.0);
            sample.orientation = q;
        }
        if (qvar) {
            sample.qvar_mv = static_cast<double>(s.qvar) / qvar_lsb_per_mv;
        }
        batch.samples.push_back(sample);
    }
    return batch;
}

TouchFrame decode_touch(const std::uint8_t* data, std::size_t size) {
    const auto p =
        decode_message<synoring_TouchFrame>(synoring_TouchFrame_fields, data, size, "TouchFrame");
    TouchFrame frame;
    frame.t_dev_us = p.t_dev_us;
    frame.active = p.active;
    if (p.active && p.position >= 0) {
        frame.position = static_cast<double>(p.position) / 1000.0;
    }
    const std::size_t capacity = sizeof(p.sensors) / sizeof(p.sensors[0]);
    const std::size_t count = p.sensors_count < capacity ? p.sensors_count : capacity;
    frame.sensors.assign(p.sensors, p.sensors + count);
    frame.boot_id = p.boot_id;
    return frame;
}

Event decode_event(const std::uint8_t* data, std::size_t size) {
    const auto p = decode_message<synoring_Event>(synoring_Event_fields, data, size, "Event");
    switch (p.which_event) {
        case synoring_Event_ack_tag: {
            Ack ack;
            ack.req_id = p.event.ack.req_id;
            ack.status = to_enum<AckStatus>(p.event.ack.status);
            ack.detail = p.event.ack.detail;
            return ack;
        }
        case synoring_Event_log_tag: {
            LogMessage log;
            log.level = to_enum<LogLevel>(p.event.log.level);
            log.t_ms = p.event.log.t_ms;
            log.text = p.event.log.text;
            return log;
        }
        case synoring_Event_profile_applied_tag: {
            ProfileApplied applied;
            applied.profile = to_enum<Profile>(p.event.profile_applied.profile);
            applied.ci_actual = p.event.profile_applied.ci_actual;
            applied.latency_actual = p.event.profile_applied.latency_actual;
            applied.phy_actual = p.event.profile_applied.phy_actual;
            applied.req_id = p.event.profile_applied.req_id;
            return applied;
        }
        case synoring_Event_time_reply_tag: {
            TimeReply reply;
            reply.req_id = p.event.time_reply.req_id;
            reply.t_dev_us = p.event.time_reply.t_dev_us;
            reply.t_dev_tx_us = p.event.time_reply.t_dev_tx_us;
            reply.boot_id = p.event.time_reply.boot_id;
            return reply;
        }
        default:
            return std::monostate{};
    }
}

Bytes encode_command(std::uint32_t req_id, const Command& command) {
    synoring_Command p;
    std::memset(&p, 0, sizeof(p));
    p.req_id = req_id;

    struct Fill {
        synoring_Command& p;

        void operator()(const std::monostate&) const {
            throw InvalidArgument("Cannot encode an empty command");
        }
        void operator()(const StartStream&) const {
            p.which_cmd = synoring_Command_start_stream_tag;
        }
        void operator()(const StopStream&) const {
            p.which_cmd = synoring_Command_stop_stream_tag;
        }
        void operator()(const SetImuConfig& c) const {
            p.which_cmd = synoring_Command_set_imu_config_tag;
            p.cmd.set_imu_config.odr_hz = c.config.odr_hz;
            p.cmd.set_imu_config.accel_fs_g = c.config.accel_fs_g;
            p.cmd.set_imu_config.gyro_fs_dps = c.config.gyro_fs_dps;
            p.cmd.set_imu_config.batch_size = c.config.batch_size;
            p.cmd.set_imu_config.orientation = c.config.orientation;
        }
        void operator()(const GetDeviceStatus&) const {
            p.which_cmd = synoring_Command_get_device_status_tag;
        }
        void operator()(const SetStreamProfile& c) const {
            p.which_cmd = synoring_Command_set_stream_profile_tag;
            synoring_SetStreamProfile& m = p.cmd.set_stream_profile;
            m = synoring_SetStreamProfile{};
            m.profile = static_cast<synoring_StreamProfile>(static_cast<std::uint32_t>(c.profile));
            if (c.custom) {
                m.has_custom = true;
                m.custom.batch_size = c.custom->batch_size;
                m.custom.ci_min = c.custom->ci_min;
                m.custom.ci_max = c.custom->ci_max;
                m.custom.latency = c.custom->latency;
                m.custom.phy = c.custom->phy;
                m.custom.on_tx_full = c.custom->on_tx_full;
                m.custom.buffer_ms = c.custom->buffer_ms;
                m.custom.motion_gate_dps = c.custom->motion_gate_dps;
            }
        }
        void operator()(const SetDeviceName& c) const {
            p.which_cmd = synoring_Command_set_device_name_tag;
            copy_name(p.cmd.set_device_name.name, sizeof(p.cmd.set_device_name.name), c.name,
                      "Device name");
        }
        void operator()(const GetDeviceTime&) const {
            p.which_cmd = synoring_Command_get_device_time_tag;
        }
        void operator()(const PowerCommand& c) const {
            p.which_cmd = synoring_Command_power_tag;
            p.cmd.power.action =
                static_cast<synoring_PowerAction>(static_cast<std::uint32_t>(c.action));
        }
        void operator()(const SetPowerPolicy& c) const {
            p.which_cmd = synoring_Command_set_power_policy_tag;
            p.cmd.set_power_policy.idle_timeout_s = c.policy.idle_timeout_s;
            p.cmd.set_power_policy.wake_on_touch = c.policy.wake_on_touch;
            p.cmd.set_power_policy.wake_on_motion = c.policy.wake_on_motion;
            p.cmd.set_power_policy.low_battery_standby = c.policy.low_battery_standby;
        }
        void operator()(const SetTouchConfig& c) const {
            p.which_cmd = synoring_Command_set_touch_config_tag;
            p.cmd.set_touch_config.enter_threshold = c.config.enter_threshold;
            p.cmd.set_touch_config.hold_threshold = c.config.hold_threshold;
            p.cmd.set_touch_config.noise_floor = c.config.noise_floor;
            p.cmd.set_touch_config.release_ms = c.config.release_ms;
            p.cmd.set_touch_config.sensitivity = c.config.sensitivity;
            fill_electrodes(p.cmd.set_touch_config, c.config);
        }
        void operator()(const RecalibrateTouch&) const {
            p.which_cmd = synoring_Command_recalibrate_touch_tag;
        }
    };
    std::visit(Fill{p}, command);

    Bytes out(synoring_Command_size);
    pb_ostream_t stream = pb_ostream_from_buffer(out.data(), out.size());
    if (!pb_encode(&stream, synoring_Command_fields, &p)) {
        throw InvalidArgument(std::string("Cannot encode ") + command_name(command) + ": " +
                              PB_GET_ERROR(&stream));
    }
    out.resize(stream.bytes_written);
    return out;
}

DecodedCommand decode_command(const std::uint8_t* data, std::size_t size) {
    const auto p =
        decode_message<synoring_Command>(synoring_Command_fields, data, size, "Command");
    DecodedCommand out;
    out.req_id = p.req_id;
    switch (p.which_cmd) {
        case synoring_Command_start_stream_tag:
            out.command = StartStream{};
            break;
        case synoring_Command_stop_stream_tag:
            out.command = StopStream{};
            break;
        case synoring_Command_set_imu_config_tag: {
            SetImuConfig c;
            c.config.odr_hz = p.cmd.set_imu_config.odr_hz;
            c.config.accel_fs_g = p.cmd.set_imu_config.accel_fs_g;
            c.config.gyro_fs_dps = p.cmd.set_imu_config.gyro_fs_dps;
            c.config.batch_size = p.cmd.set_imu_config.batch_size;
            c.config.orientation = p.cmd.set_imu_config.orientation;
            out.command = c;
            break;
        }
        case synoring_Command_get_device_status_tag:
            out.command = GetDeviceStatus{};
            break;
        case synoring_Command_set_stream_profile_tag: {
            const synoring_SetStreamProfile& m = p.cmd.set_stream_profile;
            SetStreamProfile c;
            c.profile = to_enum<Profile>(m.profile);
            if (m.has_custom) {
                CustomProfile custom;
                custom.batch_size = m.custom.batch_size;
                custom.ci_min = m.custom.ci_min;
                custom.ci_max = m.custom.ci_max;
                custom.latency = m.custom.latency;
                custom.phy = m.custom.phy;
                custom.on_tx_full = m.custom.on_tx_full;
                custom.buffer_ms = m.custom.buffer_ms;
                custom.motion_gate_dps = m.custom.motion_gate_dps;
                c.custom = custom;
            }
            out.command = c;
            break;
        }
        case synoring_Command_set_device_name_tag:
            out.command = SetDeviceName{p.cmd.set_device_name.name};
            break;
        case synoring_Command_get_device_time_tag:
            out.command = GetDeviceTime{};
            break;
        case synoring_Command_power_tag:
            out.command = PowerCommand{to_enum<PowerAction>(p.cmd.power.action)};
            break;
        case synoring_Command_set_power_policy_tag: {
            SetPowerPolicy c;
            c.policy.idle_timeout_s = p.cmd.set_power_policy.idle_timeout_s;
            c.policy.wake_on_touch = p.cmd.set_power_policy.wake_on_touch;
            c.policy.wake_on_motion = p.cmd.set_power_policy.wake_on_motion;
            c.policy.low_battery_standby = p.cmd.set_power_policy.low_battery_standby;
            out.command = c;
            break;
        }
        case synoring_Command_set_touch_config_tag:
            out.command = SetTouchConfig{touch_config_from(p.cmd.set_touch_config)};
            break;
        case synoring_Command_recalibrate_touch_tag:
            out.command = RecalibrateTouch{};
            break;
        default:
            out.command = std::monostate{};
            break;
    }
    return out;
}

bool stamp(ImuBatch& batch, DeviceClock& clock, double arrival_mono, bool force_boundary) {
    batch.stream_boundary = batch.stream_boundary || force_boundary;
    if (!clock.set_boot(batch.boot_id)) {
        return false;
    }
    if (batch.stream_boundary && batch.boot_id == 0) {
        clock.reset();
    }
    batch.calibration_id = clock.calibration() ? clock.calibration()->calibration_id : 0;
    batch.t_arrival_mono = arrival_mono;
    batch.t_arrival_host = arrival_mono + clock.wall_delta();
    // Anchor the passive estimate to the newest sample: its batching delay is
    // the smallest and is known.
    const double newest_step =
        (static_cast<double>(batch.samples.size()) - 1.0) * batch.sample_period_us;
    clock.observe(static_cast<std::int64_t>(batch.t_dev_us) + round_half_even(newest_step),
                  arrival_mono);
    for (ImuSample& sample : batch.samples) {
        sample.t_host = clock.map(static_cast<std::int64_t>(sample.t_dev_us));
    }
    batch.t_host = batch.samples.empty() ? clock.map(static_cast<std::int64_t>(batch.t_dev_us))
                                         : batch.samples.front().t_host;
    return true;
}

bool stamp(TouchFrame& frame, DeviceClock& clock, double arrival_mono) {
    if (!clock.set_boot(frame.boot_id)) {
        return false;
    }
    clock.observe(static_cast<std::int64_t>(frame.t_dev_us), arrival_mono);
    frame.t_host = clock.map(static_cast<std::int64_t>(frame.t_dev_us));
    frame.calibration_id = clock.calibration() ? clock.calibration()->calibration_id : 0;
    frame.t_arrival_mono = arrival_mono;
    frame.t_arrival_host = arrival_mono + clock.wall_delta();
    return true;
}

}  // namespace codec
}  // namespace synosdk
