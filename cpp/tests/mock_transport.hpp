// SPDX-License-Identifier: Apache-2.0
//
// A scripted ring for the session tests: a Transport that answers reads from
// a device model, acknowledges commands, and lets a test inject notifications,
// drop the link, swap the device, or stay silent.
#pragma once

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "pbwire.hpp"
#include "synosdk/synosdk.hpp"

namespace mock {

using synosdk::Bytes;
using synosdk::Channel;

/// What one simulated ring reports.
struct Device {
    std::string address = "AA:BB:CC:DD:EE:01";
    std::string serial = "0123456789abcdef";
    std::string name = "SynoRing_cdef";
    std::uint32_t proto_version = 101;  // 0.1.1
    std::uint64_t boot_id = 0x1111;
    bool orientation = true;
    bool qvar = false;
    int rssi_dbm = -50;
    std::uint32_t drops = 0;
    bool vin_present = false;
    bool hard_reset_on_battery = false;
};

inline Bytes info_payload(const Device& d) {
    pbwire::Writer imu;
    imu.str(1, "LSM6DSV16X").varint(2, 0x70).varint(3, 1);
    pbwire::Writer touch;
    touch.str(1, "MBR3").varint(2, 0x9a).varint(3, 1).varint(4, 6);
    pbwire::Writer caps;
    caps.packed(1, {60, 120, 240, 480})
        .packed(2, {2, 4, 8, 16})
        .packed(3, {250, 500, 1000, 2000})
        .varint(4, 1)
        .varint(5, 12)
        .packed(6, {0, 1, 2, 3, 4})
        .varint(7, 1)
        .varint(8, d.hard_reset_on_battery ? 1 : 0)
        .varint(9, 0)
        .varint(10, d.orientation ? 1 : 0)
        .varint(11, d.orientation ? 240 : 0);
    if (d.qvar) {
        caps.varint(12, 1);
    }
    pbwire::Writer info;
    info.varint(1, d.proto_version)
        .str(2, d.serial)
        .str(3, "SynoRing")
        .str(4, "v4")
        .str(5, "0.1.0")
        .msg(6, imu)
        .msg(7, touch)
        .msg(8, caps)
        .str(9, d.name)
        .varint(10, d.boot_id);
    return info.data();
}

struct StatusFields {
    bool streaming = false;
    synosdk::ImuConfig imu;
    std::uint32_t profile = 0;
    std::uint32_t conn_interval_us = 0;
    std::uint32_t conn_latency = 0;
    std::uint32_t drops = 0;
    bool vin_present = false;
    std::uint64_t boot_id = 0;
    bool has_touch_config = false;
    synosdk::TouchConfig touch_config;
};

inline Bytes status_payload(const StatusFields& s) {
    pbwire::Writer st;
    st.varint(2, 0)
        .str(3, "0.1.0")
        .varint(4, 123456)
        .varint(6, s.streaming ? 1 : 0)
        .varint(7, s.imu.odr_hz)
        .varint(8, s.imu.accel_fs_g)
        .varint(9, s.imu.gyro_fs_dps)
        .varint(10, s.imu.batch_size)
        .varint(11, s.profile)
        .varint(12, s.conn_interval_us)
        .varint(13, s.conn_latency)
        .varint(14, 2)
        .varint(16, s.vin_present ? 1 : 0)
        .varint(18, s.drops)
        .varint(21, s.boot_id)
        .varint(23, s.imu.orientation ? 1 : 0);
    if (s.has_touch_config) {
        pbwire::Writer tc;
        tc.varint(1, s.touch_config.enter_threshold)
            .varint(2, s.touch_config.hold_threshold)
            .varint(3, s.touch_config.noise_floor)
            .varint(4, s.touch_config.release_ms)
            .varint(5, s.touch_config.sensitivity);
        if (!s.touch_config.electrode_sensitivity_offset.empty()) {
            const auto& offsets = s.touch_config.electrode_sensitivity_offset;
            tc.packed_sint(6, std::vector<std::int64_t>(offsets.begin(), offsets.end()));
        }
        if (!s.touch_config.electrode_gain_pct.empty()) {
            const auto& gains = s.touch_config.electrode_gain_pct;
            tc.packed(7, std::vector<std::uint64_t>(gains.begin(), gains.end()));
        }
        st.msg(20, tc);
    }
    return st.data();
}

struct RawSample {
    std::int32_t ax = 0, ay = 0, az = 0, gx = 0, gy = 0, gz = 0;
    std::int32_t qvar = 0;
};

/// Build an ImuBatch payload. `quats` holds x, y, z as raw int16 per sample;
/// leave it empty for a batch without orientation.
inline Bytes imu_payload(std::uint32_t seq, std::uint64_t t_dev_us,
                         const std::vector<RawSample>& samples, std::uint64_t boot_id,
                         bool boundary = false, std::uint32_t odr_hz = 240,
                         const std::vector<std::int16_t>& quats = {},
                         double sample_period_us = 0.0) {
    pbwire::Writer batch;
    batch.varint(2, odr_hz).varint(3, seq);
    for (const RawSample& s : samples) {
        pbwire::Writer sample;
        sample.sint(1, s.ax).sint(2, s.ay).sint(3, s.az).sint(4, s.gx).sint(5, s.gy).sint(6, s.gz);
        if (s.qvar != 0) {
            sample.sint(7, s.qvar);
        }
        batch.msg(4, sample);
    }
    batch.varint(5, t_dev_us);
    if (boundary) {
        batch.varint(6, 1);
    }
    if (sample_period_us != 0.0) {
        batch.f64(7, sample_period_us);
    }
    if (boot_id != 0) {
        batch.varint(8, boot_id);
    }
    if (!quats.empty()) {
        Bytes raw;
        for (std::int16_t q : quats) {
            const auto u = static_cast<std::uint16_t>(q);
            raw.push_back(static_cast<std::uint8_t>(u & 0xff));
            raw.push_back(static_cast<std::uint8_t>(u >> 8));
        }
        batch.bytes(9, raw);
    }
    return batch.data();
}

inline Bytes touch_payload(std::uint64_t t_dev_us, bool active, std::int32_t position,
                           const std::vector<std::int64_t>& sensors, std::uint64_t boot_id) {
    pbwire::Writer frame;
    frame.varint(2, active ? 1 : 0).sint(3, position);
    if (!sensors.empty()) {
        frame.packed_sint(4, sensors);
    }
    frame.varint(5, t_dev_us);
    if (boot_id != 0) {
        frame.varint(6, boot_id);
    }
    return frame.data();
}

inline Bytes ack_payload(std::uint32_t req_id, synosdk::AckStatus status = synosdk::AckStatus::Ok,
                         const std::string& detail = {}) {
    pbwire::Writer ack;
    ack.varint(1, req_id);
    if (status != synosdk::AckStatus::Ok) {
        ack.varint(2, static_cast<std::uint32_t>(status));
    }
    if (!detail.empty()) {
        ack.str(3, detail);
    }
    pbwire::Writer event;
    event.msg(1, ack);
    return event.data();
}

class MockTransport : public synosdk::Transport {
public:
    MockTransport() { devices_.push_back(Device{}); }

    // --- script ----------------------------------------------------------

    /// Replace the rings in range.
    void set_devices(std::vector<Device> devices) {
        std::lock_guard<std::mutex> lock(mutex_);
        devices_ = std::move(devices);
    }
    /// Edit the ring at `index` (0 = the only one unless set_devices was used).
    template <typename F>
    void edit_device(F&& edit, std::size_t index = 0) {
        std::lock_guard<std::mutex> lock(mutex_);
        edit(devices_.at(index));
    }
    /// The next `count` connect() calls fail with Timeout.
    void fail_connects(int count) {
        std::lock_guard<std::mutex> lock(mutex_);
        fail_connects_ = count;
    }
    /// connect() blocks until disconnect() is called, then throws Disconnected.
    void block_connects(bool block) {
        std::lock_guard<std::mutex> lock(mutex_);
        block_connects_ = block;
    }
    /// Reject the named command with `status`.
    void reject(const std::string& command, synosdk::AckStatus status, std::string detail = {}) {
        std::lock_guard<std::mutex> lock(mutex_);
        rejects_[command] = {status, std::move(detail)};
    }
    void accept(const std::string& command) {
        std::lock_guard<std::mutex> lock(mutex_);
        rejects_.erase(command);
        silent_.erase(command);
    }
    /// Never answer the named command.
    void ignore(const std::string& command) {
        std::lock_guard<std::mutex> lock(mutex_);
        silent_.insert(command);
    }
    /// Send profile_applied / time_reply before (true) or after the ack.
    void reply_before_ack(bool before) {
        std::lock_guard<std::mutex> lock(mutex_);
        reply_before_ack_ = before;
    }
    /// Negotiated connection interval reported by profile_applied (1.25 ms units).
    void set_ci_actual(std::uint32_t ci) {
        std::lock_guard<std::mutex> lock(mutex_);
        ci_actual_ = ci;
    }
    /// Peripheral latency reported by profile_applied.
    void set_latency_actual(std::uint32_t latency) {
        std::lock_guard<std::mutex> lock(mutex_);
        latency_actual_ = latency;
    }
    /// A reboot command drops the link after acknowledging and changes boot_id.
    void reboot_on_power(bool enable) {
        std::lock_guard<std::mutex> lock(mutex_);
        reboot_on_power_ = enable;
    }
    void set_touch_config(const synosdk::TouchConfig& config) {
        std::lock_guard<std::mutex> lock(mutex_);
        status_.has_touch_config = true;
        status_.touch_config = config;
    }

    // --- injection -------------------------------------------------------

    /// Send a notification as the ring would. Returns false (and sends
    /// nothing) when the channel is not subscribed or the link is down.
    bool notify(Channel channel, const Bytes& payload) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!connected_ || subscriptions_.count(channel) == 0) {
                return false;
            }
        }
        deliver(channel, payload);
        return true;
    }
    bool notify(Channel channel, const Bytes& payload, double arrival_mono) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!connected_ || subscriptions_.count(channel) == 0) {
                return false;
            }
        }
        deliver(channel, payload, arrival_mono);
        return true;
    }
    /// Lose the link without the session having asked for it.
    void drop_link(const std::string& reason = "LINK_LOST") {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!connected_) {
                return;
            }
            connected_ = false;
            subscriptions_.clear();
        }
        notify_link_lost(reason);
    }

    // --- observation -----------------------------------------------------

    std::vector<std::string> commands() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return command_names_;
    }
    std::vector<synosdk::codec::DecodedCommand> decoded_commands() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return commands_;
    }
    std::vector<Bytes> raw_commands() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return raw_commands_;
    }
    void clear_commands() {
        std::lock_guard<std::mutex> lock(mutex_);
        command_names_.clear();
        commands_.clear();
        raw_commands_.clear();
    }
    std::size_t count(const std::string& command) const {
        std::lock_guard<std::mutex> lock(mutex_);
        return static_cast<std::size_t>(
            std::count(command_names_.begin(), command_names_.end(), command));
    }
    bool subscribed(Channel channel) const {
        std::lock_guard<std::mutex> lock(mutex_);
        return subscriptions_.count(channel) != 0;
    }
    int connect_count() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return connect_count_;
    }
    int scan_count() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return scan_count_;
    }
    bool connected() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return connected_;
    }
    bool streaming() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return status_.streaming;
    }
    std::uint64_t boot_id() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return current_.boot_id;
    }
    /// Device time "now", microseconds; the ring's clock runs 100 s ahead of
    /// the host monotonic clock.
    static std::uint64_t device_now_us() {
        return static_cast<std::uint64_t>((synosdk::monotonic_now() + 100.0) * 1e6);
    }

    // --- Transport -------------------------------------------------------

    std::vector<synosdk::Advertisement> scan(std::chrono::milliseconds timeout,
                                             const ScanFilter& stop_when = {}) override {
        std::vector<synosdk::Advertisement> found;
        bool stop = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            ++scan_count_;
            for (const Device& d : devices_) {
                synosdk::Advertisement adv;
                adv.address = d.address;
                adv.name = d.name;
                adv.rssi_dbm = d.rssi_dbm;
                found.push_back(adv);
            }
        }
        for (const auto& adv : found) {
            stop = stop || (stop_when && stop_when(adv));
        }
        if (!stop) {
            // A real scan with nothing new to report runs to its timeout.
            std::this_thread::sleep_for(std::min(timeout, std::chrono::milliseconds(20)));
        }
        return found;
    }

    void connect(const std::string& address, std::chrono::milliseconds) override {
        std::unique_lock<std::mutex> lock(mutex_);
        ++connect_count_;
        if (block_connects_) {
            const int epoch = disconnect_epoch_;
            cv_.wait(lock, [&] { return disconnect_epoch_ != epoch; });
            throw synosdk::Disconnected("connect aborted by disconnect()");
        }
        if (fail_connects_ > 0) {
            --fail_connects_;
            throw synosdk::Timeout("mock: connection attempt timed out");
        }
        for (const Device& d : devices_) {
            if (d.address == address) {
                current_ = d;
                connected_ = true;
                subscriptions_.clear();
                status_.streaming = false;
                status_.profile = 0;
                status_.boot_id = d.boot_id;
                status_.drops = d.drops;
                status_.vin_present = d.vin_present;
                return;
            }
        }
        throw synosdk::NotFound("mock: no device at " + address);
    }

    void disconnect() override {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            connected_ = false;
            subscriptions_.clear();
            ++disconnect_epoch_;
        }
        cv_.notify_all();
    }

    Bytes read(Channel channel, std::chrono::milliseconds) override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!connected_) {
            throw synosdk::Disconnected("mock: not connected");
        }
        if (channel == Channel::Info) {
            return info_payload(current_);
        }
        if (channel == Channel::Status) {
            StatusFields status = status_;
            status.touch_config = reported_touch();
            return status_payload(status);
        }
        throw synosdk::TransportError("mock: channel is not readable");
    }

    void write(Channel channel, const Bytes& data, std::chrono::milliseconds) override {
        std::vector<Bytes> replies;
        bool reboot = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!connected_) {
                throw synosdk::Disconnected("mock: not connected");
            }
            if (channel != Channel::Command) {
                throw synosdk::TransportError("mock: channel is not writable");
            }
            const auto decoded = synosdk::codec::decode_command(data);
            const std::string name = synosdk::codec::command_name(decoded.command);
            raw_commands_.push_back(data);
            commands_.push_back(decoded);
            command_names_.push_back(name);
            if (silent_.count(name) != 0) {
                return;
            }
            const auto rejected = rejects_.find(name);
            if (rejected != rejects_.end()) {
                replies.push_back(
                    ack_payload(decoded.req_id, rejected->second.first, rejected->second.second));
            } else {
                Bytes extra;
                const synosdk::AckStatus status = apply(decoded, extra, reboot);
                const Bytes ack = ack_payload(decoded.req_id, status);
                if (!extra.empty() && reply_before_ack_) {
                    replies.push_back(extra);
                }
                replies.push_back(ack);
                if (!extra.empty() && !reply_before_ack_) {
                    replies.push_back(extra);
                }
            }
        }
        // Events only reach a host that enabled the notification.
        for (const Bytes& reply : replies) {
            notify(Channel::Event, reply);
        }
        if (reboot) {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                for (Device& d : devices_) {
                    if (d.address == current_.address) {
                        d.boot_id += 1;
                    }
                }
            }
            drop_link();
        }
    }

    void subscribe(Channel channel) override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!connected_) {
            throw synosdk::Disconnected("mock: not connected");
        }
        subscriptions_.insert(channel);
    }

    void unsubscribe(Channel channel) override {
        std::lock_guard<std::mutex> lock(mutex_);
        subscriptions_.erase(channel);
    }

    synosdk::LinkInfo link_info() const override {
        std::lock_guard<std::mutex> lock(mutex_);
        synosdk::LinkInfo info;
        info.connected = connected_;
        info.address = current_.address;
        info.rssi_dbm = current_.rssi_dbm;
        info.mtu = 247;
        return info;
    }

private:
    // Called with mutex_ held. The touch configuration as the ring reports
    // it: from protocol 0.1.1 on with both per-electrode lists, before that
    // with neither.
    synosdk::TouchConfig reported_touch() const {
        synosdk::TouchConfig config = status_.touch_config;
        if (current_.proto_version < 101) {
            config.electrode_sensitivity_offset.clear();
            config.electrode_gain_pct.clear();
            return config;
        }
        if (config.electrode_sensitivity_offset.empty()) {
            config.electrode_sensitivity_offset.assign(6, 0);
        }
        if (config.electrode_gain_pct.empty()) {
            config.electrode_gain_pct.assign(6, 100);
        }
        return config;
    }

    // Called with mutex_ held. Returns the status of the acknowledgement.
    synosdk::AckStatus apply(const synosdk::codec::DecodedCommand& decoded, Bytes& extra,
                             bool& reboot) {
        namespace codec = synosdk::codec;
        if (std::holds_alternative<codec::StartStream>(decoded.command)) {
            status_.streaming = true;
        } else if (std::holds_alternative<codec::StopStream>(decoded.command)) {
            status_.streaming = false;
        } else if (const auto* imu = std::get_if<codec::SetImuConfig>(&decoded.command)) {
            status_.imu = imu->config;
        } else if (const auto* profile = std::get_if<codec::SetStreamProfile>(&decoded.command)) {
            status_.profile = static_cast<std::uint32_t>(profile->profile);
            pbwire::Writer applied;
            applied.varint(1, status_.profile)
                .varint(2, ci_actual_)
                .varint(3, latency_actual_)
                .varint(4, 2)
                .varint(5, decoded.req_id);
            pbwire::Writer event;
            event.msg(3, applied);
            extra = event.data();
        } else if (std::holds_alternative<codec::GetDeviceTime>(decoded.command)) {
            const std::uint64_t now = device_now_us();
            pbwire::Writer reply;
            reply.varint(1, decoded.req_id)
                .varint(2, now)
                .varint(3, now)
                .varint(4, current_.boot_id);
            pbwire::Writer event;
            event.msg(4, reply);
            extra = event.data();
        } else if (const auto* touch = std::get_if<codec::SetTouchConfig>(&decoded.command)) {
            // An empty list keeps the ring's values; a ring older than 0.1.1
            // skips both lists (reported_touch drops them again).
            synosdk::TouchConfig next = touch->config;
            const synosdk::TouchConfig kept = reported_touch();
            if (next.electrode_sensitivity_offset.empty()) {
                next.electrode_sensitivity_offset = kept.electrode_sensitivity_offset;
            }
            if (next.electrode_gain_pct.empty()) {
                next.electrode_gain_pct = kept.electrode_gain_pct;
            }
            if (current_.proto_version >= 101) {
                if (next.electrode_sensitivity_offset.size() != 6 ||
                    next.electrode_gain_pct.size() != 6) {
                    return synosdk::AckStatus::Range;
                }
                for (const std::int32_t offset : next.electrode_sensitivity_offset) {
                    const std::int64_t level = static_cast<std::int64_t>(next.sensitivity) + offset;
                    if (level < 0 || level > 3) {
                        return synosdk::AckStatus::Range;
                    }
                }
            }
            status_.has_touch_config = true;
            status_.touch_config = next;
        } else if (std::holds_alternative<codec::RecalibrateTouch>(decoded.command)) {
            if (current_.proto_version < 101) {
                return synosdk::AckStatus::Unsupported;  // a command the ring does not know
            }
        } else if (const auto* power = std::get_if<codec::PowerCommand>(&decoded.command)) {
            const bool is_reboot = power->action == synosdk::PowerAction::RebootSoft ||
                                   power->action == synosdk::PowerAction::RebootHard;
            reboot = is_reboot && reboot_on_power_;
        } else if (const auto* name = std::get_if<codec::SetDeviceName>(&decoded.command)) {
            current_.name = name->name;
        }
        return synosdk::AckStatus::Ok;
    }

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::vector<Device> devices_;
    Device current_;
    StatusFields status_;
    bool connected_ = false;
    std::set<Channel> subscriptions_;
    int connect_count_ = 0;
    int scan_count_ = 0;
    int fail_connects_ = 0;
    bool block_connects_ = false;
    int disconnect_epoch_ = 0;
    bool reply_before_ack_ = true;
    bool reboot_on_power_ = false;
    std::uint32_t ci_actual_ = 6;
    std::uint32_t latency_actual_ = 0;
    std::map<std::string, std::pair<synosdk::AckStatus, std::string>> rejects_;
    std::set<std::string> silent_;
    std::vector<std::string> command_names_;
    std::vector<synosdk::codec::DecodedCommand> commands_;
    std::vector<Bytes> raw_commands_;
};

}  // namespace mock
