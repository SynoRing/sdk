// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <exception>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "bounded_queue.hpp"
#include "stats.hpp"
#include "synosdk/clock.hpp"
#include "synosdk/codec.hpp"
#include "synosdk/ring.hpp"
#include "synosdk/transport.hpp"
#include "synosdk/types.hpp"

namespace synosdk {
namespace detail {

template <typename... Args>
struct CallbackEntry {
    CallbackId id = 0;
    std::function<void(const Args&...)> fn;
    std::atomic<bool> alive{true};
};

template <typename... Args>
using CallbackList = std::vector<std::shared_ptr<CallbackEntry<Args...>>>;

/// State shared between an `ImuStream` handle and the session's receive path.
struct StreamState {
    explicit StreamState(std::size_t capacity) : queue(capacity) {}

    /// Batches for `pop`, and the newest sample for `latest`.
    BoundedQueue<ImuBatch, ImuSample> queue;

    mutable std::mutex mutex;  // guards everything below
    Statistics stats;
    ImuConfig config;
    Profile profile = Profile::Realtime;
    std::optional<CustomProfile> custom;
    bool idle_on_exit = true;
    bool active = false;
    bool stopped = false;
    std::uint32_t firmware_drops_base = 0;
    Tare tare;
    std::optional<Quaternion> latest_raw_orientation;
    CallbackList<ImuBatch> batch_callbacks;
    CallbackList<ImuSample> sample_callbacks;
};

/// One device session: handshake, command/acknowledgement matching, receive
/// path, reconnection and clock maintenance. `Ring` and `ImuStream` are thin
/// handles over this class.
///
/// Threads: a receive thread decodes and dispatches every incoming packet and
/// runs reconnection; a worker thread restores state after a reconnection
/// (which needs the receive thread to stay responsive for acknowledgements)
/// and refreshes the clock calibration.
class Session : public std::enable_shared_from_this<Session> {
public:
    static std::shared_ptr<Session> open(ConnectOptions options);
    ~Session();

    void close() noexcept;

    bool is_connected() const;
    DeviceInfo info() const;
    DeviceStatus status();
    DeviceStatus cached_status() const;
    LinkInfo link() const;

    CallbackId add_touch(std::function<void(const TouchFrame&)> fn);
    CallbackId add_status(std::function<void(const DeviceStatus&)> fn);
    CallbackId add_connection(std::function<void(const ConnectionEvent&)> fn);
    CallbackId add_log(std::function<void(const LogMessage&)> fn);
    void remove_callback(CallbackId id);

    std::shared_ptr<StreamState> start_imu(const StreamOptions& options);
    void stop_imu(const std::shared_ptr<StreamState>& stream);
    StreamStats stream_stats(const StreamState& stream) const;
    void add_batch_callback(StreamState& stream, std::function<void(const ImuBatch&)> fn);
    void add_sample_callback(StreamState& stream, std::function<void(const ImuSample&)> fn);

    void set_imu_config(const ImuConfig& config);
    LinkParams set_profile(Profile profile, const std::optional<CustomProfile>& custom);
    void start_stream();
    void stop_stream();
    void set_name(const std::string& name);
    TouchConfig set_touch_config(const TouchConfig& config);
    TouchConfig recalibrate_touch();
    void set_power_policy(const PowerPolicy& policy);
    double link_timeout(double minimum_s) const;

    ClockSync sync_clock();
    ClockState clock() const;

    void power_off(PowerAction action, const char* reason);
    RebootKind reboot(RebootKind kind, std::chrono::milliseconds timeout);

private:
    enum class ReplyKind { None, ProfileApplied, TimeReply };

    struct Pending {
        ReplyKind want = ReplyKind::None;
        std::optional<codec::Ack> ack;
        bool has_reply = false;
        codec::Event reply;
        double reply_arrival = 0.0;
        std::exception_ptr error;
    };

    struct CommandResult {
        codec::Event reply;
        double start = 0.0;    // host monotonic time just before the write
        double arrived = 0.0;  // host monotonic arrival of the reply
    };

    struct Item {
        bool link_lost = false;
        Channel channel = Channel::Event;
        Bytes data;
        double arrival = 0.0;
        std::string reason;
    };

    explicit Session(ConnectOptions options);

    void start();
    void connect_first();
    void handshake(const std::string& expect_serial);
    void safe_disconnect() noexcept;

    void enqueue(Channel channel, Bytes data, double arrival);
    void enqueue_link_lost(const std::string& reason);
    bool next_item(Item& out);

    void rx_loop();
    void worker_loop();
    void handle_packet(Item& item);
    void handle_event(const Item& item);
    void handle_imu(const Item& item);
    void deliver_batch(StreamState& stream, ImuBatch batch, double arrival_wall);
    void restore();
    void ensure_clock(bool force);

    CommandResult command(const codec::Command& command, ReplyKind reply = ReplyKind::None,
                          double minimum_timeout_s = -1.0);
    void fail_pending_locked(const std::exception_ptr& error);
    void validate_imu_config(const ImuConfig& config) const;
    void ensure_not_in_callback(const char* what) const;
    void quiesce();
    void publish_connection(const ConnectionEvent& event);
    void join_or_detach(std::thread& thread) noexcept;

    template <typename... Args>
    CallbackId add_callback(CallbackList<Args...>& list, std::function<void(const Args&...)> fn);
    /// Call every live callback of `list` (a snapshot taken by the caller).
    template <typename... Args>
    void invoke(const CallbackList<Args...>& list, const Args&... args);
    /// Snapshot a session-level callback list and call it.
    template <typename... Args>
    void publish(const CallbackList<Args...>& list, const Args&... args);

    ConnectOptions options_;
    std::shared_ptr<Transport> transport_;
    std::string address_;

    // Session state. cv_ is notified on every change that a waiter may care
    // about: acknowledgements, readiness, generation, closing, restore requests.
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    DeviceInfo info_;
    DeviceStatus status_;
    DeviceClock clock_;
    bool ready_ = false;
    bool closing_ = false;
    bool terminal_ = false;
    std::exception_ptr terminal_error_;
    std::uint64_t generation_ = 0;
    std::string disconnect_reason_;
    bool force_boundary_ = false;
    bool restore_requested_ = false;
    bool reconnect_forced_ = false;
    std::uint32_t req_id_ = 0;
    std::map<std::uint32_t, std::shared_ptr<Pending>> pending_;
    std::shared_ptr<StreamState> stream_;
    CallbackId next_callback_id_ = 1;
    CallbackList<TouchFrame> touch_callbacks_;
    CallbackList<DeviceStatus> status_callbacks_;
    CallbackList<ConnectionEvent> connection_callbacks_;
    CallbackList<LogMessage> log_callbacks_;

    std::mutex io_mutex_;          // one blocking transport call at a time
    std::mutex profile_mutex_;     // one profile change at a time
    std::mutex clock_sync_mutex_;  // one calibration at a time
    // Held while user callbacks run, so that removing a callback or stopping
    // a stream can wait for a call in progress.
    std::recursive_mutex dispatch_mutex_;

    // Packets from the transport, waiting for the receive thread.
    std::mutex in_mutex_;
    std::condition_variable in_cv_;
    std::deque<Item> in_;
    bool in_stop_ = false;
    std::atomic<std::uint64_t> ingress_overflow_{0};

    std::thread rx_thread_;
    std::thread worker_thread_;
};

}  // namespace detail
}  // namespace synosdk
