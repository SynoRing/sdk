// SPDX-License-Identifier: Apache-2.0
#include "session.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <set>
#include <utility>

#include "log.hpp"
#include "synosdk/version.hpp"

namespace synosdk {
namespace detail {
namespace {

using Clock = std::chrono::steady_clock;

constexpr std::size_t ingress_capacity = 512;
constexpr double clock_refresh_s = 30.0;
constexpr int clock_probe_count = 8;
// First protocol version (wire value of 0.1.1) with per-electrode touch tuning.
constexpr std::uint32_t electrode_tuning_proto = 101;

// The session whose callbacks the current thread is running, if any.
thread_local const Session* tls_dispatching = nullptr;

struct DispatchScope {
    explicit DispatchScope(const Session* session) : previous(tls_dispatching) {
        tls_dispatching = session;
    }
    ~DispatchScope() { tls_dispatching = previous; }
    const Session* previous;
};

std::chrono::duration<double> seconds(double value) {
    return std::chrono::duration<double>(value);
}

double as_seconds(std::chrono::milliseconds value) {
    return std::chrono::duration<double>(value).count();
}

std::chrono::milliseconds to_ms(double seconds_value) {
    return std::chrono::milliseconds(
        static_cast<std::int64_t>(std::ceil(std::max(0.001, seconds_value) * 1000.0)));
}

bool contains(const std::vector<std::uint32_t>& values, std::uint32_t value) {
    return std::find(values.begin(), values.end(), value) != values.end();
}

// 1..26 bytes of well-formed UTF-8 without control characters.
bool valid_device_name(const std::string& name) {
    if (name.empty() || name.size() > 26) {
        return false;
    }
    std::size_t i = 0;
    while (i < name.size()) {
        const auto c = static_cast<unsigned char>(name[i]);
        std::size_t extra = 0;
        std::uint32_t code = 0;
        if (c < 0x80) {
            if (c < 0x20 || c == 0x7f) {
                return false;
            }
            code = c;
        } else if ((c & 0xe0) == 0xc0) {
            extra = 1;
            code = c & 0x1fu;
        } else if ((c & 0xf0) == 0xe0) {
            extra = 2;
            code = c & 0x0fu;
        } else if ((c & 0xf8) == 0xf0) {
            extra = 3;
            code = c & 0x07u;
        } else {
            return false;
        }
        if (extra > 0 && i + extra >= name.size()) {
            return false;  // truncated sequence
        }
        for (std::size_t k = 1; k <= extra; ++k) {
            const auto t = static_cast<unsigned char>(name[i + k]);
            if ((t & 0xc0) != 0x80) {
                return false;
            }
            code = (code << 6) | (t & 0x3fu);
        }
        static const std::uint32_t minimum[] = {0, 0x80, 0x800, 0x10000};
        if (code < minimum[extra] || code > 0x10ffff || (code >= 0xd800 && code <= 0xdfff) ||
            (code >= 0x80 && code < 0xa0)) {
            return false;  // overlong, out of range, surrogate, or C1 control
        }
        i += extra + 1;
    }
    return true;
}

template <typename F>
struct Finally {
    F f;
    ~Finally() { f(); }
};
template <typename F>
Finally(F) -> Finally<F>;

}  // namespace

// --- lifetime -------------------------------------------------------------

Session::Session(ConnectOptions options)
    : options_(std::move(options)), transport_(options_.transport) {}

std::shared_ptr<Session> Session::open(ConnectOptions options) {
    if (!options.transport) {
        options.transport = make_default_transport();
    }
    if (options.timeout <= std::chrono::milliseconds::zero()) {
        throw InvalidArgument("ConnectOptions::timeout must be positive");
    }
    std::shared_ptr<Session> session(new Session(std::move(options)));
    try {
        session->start();
    } catch (...) {
        session->close();
        throw;
    }
    return session;
}

Session::~Session() { close(); }

void Session::start() {
    transport_->set_listener(Transport::Listener{
        [this](Channel channel, Bytes data, double arrival) {
            enqueue(channel, std::move(data), arrival);
        },
        [this](const std::string& reason) { enqueue_link_lost(reason); },
    });
    connect_first();
    rx_thread_ = std::thread([self = shared_from_this()] { self->rx_loop(); });
    ensure_clock(true);
    worker_thread_ = std::thread([self = shared_from_this()] { self->worker_loop(); });
    ConnectionEvent event;
    event.kind = ConnectionEvent::Kind::Connected;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        event.serial = info_.serial;
        event.boot_id = clock_.boot_id();
    }
    publish_connection(event);
}

void Session::close() noexcept {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closing_) {
            return;
        }
        closing_ = true;
    }
    cv_.notify_all();

    // Stop the stream on the ring while commands still work.
    std::shared_ptr<StreamState> stream;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stream = stream_;
    }
    if (stream && tls_dispatching != this) {
        try {
            stop_imu(stream);
        } catch (...) {
            // Closing regardless: the link is about to go away.
        }
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        ready_ = false;
        fail_pending_locked(std::make_exception_ptr(Disconnected("Ring session closed.")));
    }
    cv_.notify_all();
    {
        std::lock_guard<std::mutex> lock(in_mutex_);
        in_stop_ = true;
    }
    in_cv_.notify_all();

    // Also aborts a reconnection attempt blocked inside the transport.
    safe_disconnect();
    join_or_detach(worker_thread_);
    join_or_detach(rx_thread_);
    safe_disconnect();
    if (transport_) {
        transport_->set_listener({});
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        stream = std::move(stream_);
        stream_.reset();
    }
    if (stream) {
        {
            std::lock_guard<std::mutex> lock(stream->mutex);
            stream->active = false;
        }
        stream->queue.close();
    }
}

void Session::join_or_detach(std::thread& thread) noexcept {
    if (!thread.joinable()) {
        return;
    }
    if (thread.get_id() == std::this_thread::get_id()) {
        // close() from inside a callback: the thread keeps the session alive
        // through its own shared_ptr and exits right after the callback.
        thread.detach();
    } else {
        thread.join();
    }
}

void Session::safe_disconnect() noexcept {
    try {
        if (transport_) {
            transport_->disconnect();
        }
    } catch (...) {
    }
}

// --- connection -----------------------------------------------------------

void Session::connect_first() {
    if (!options_.address.empty()) {
        address_ = options_.address;
        handshake(options_.serial);
        return;
    }
    const auto deadline = Clock::now() + options_.timeout;
    std::set<std::string> tried;
    std::string last_error;
    for (;;) {
        const auto remaining =
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now());
        if (remaining <= std::chrono::milliseconds::zero()) {
            break;
        }
        std::vector<Advertisement> found;
        {
            std::lock_guard<std::mutex> io(io_mutex_);
            found = transport_->scan(remaining, [&tried](const Advertisement& adv) {
                return tried.count(adv.address) == 0;
            });
        }
        std::vector<Advertisement> candidates;
        for (Advertisement& adv : found) {
            if (tried.count(adv.address) == 0) {
                candidates.push_back(std::move(adv));
            }
        }
        if (candidates.empty()) {
            break;
        }
        // Strongest signal first; devices without an RSSI reading last.
        std::stable_sort(candidates.begin(), candidates.end(),
                         [](const Advertisement& a, const Advertisement& b) {
                             return a.rssi_dbm.value_or(-1000) > b.rssi_dbm.value_or(-1000);
                         });
        for (const Advertisement& candidate : candidates) {
            tried.insert(candidate.address);
            address_ = candidate.address;
            try {
                handshake(options_.serial);
                return;
            } catch (const std::exception& e) {
                safe_disconnect();
                if (options_.serial.empty()) {
                    throw;  // No selection to continue: report what went wrong.
                }
                last_error = e.what();
            }
        }
    }
    std::string message;
    if (options_.serial.empty()) {
        message = std::string("No SynoRing found (service ") + service_uuid +
                  "); move it closer or wake it.";
    } else {
        message = "No SynoRing with serial " + options_.serial + " found among " +
                  std::to_string(tried.size()) + " ring(s) in range; move it closer or wake it.";
        if (!last_error.empty()) {
            message += " Last candidate: " + last_error;
        }
    }
    throw NotFound(message);
}

void Session::handshake(const std::string& expect_serial) {
    const auto timeout = options_.timeout;
    {
        // Whatever is still queued belongs to a previous connection.
        std::lock_guard<std::mutex> lock(in_mutex_);
        in_.clear();
    }
    Bytes raw_info;
    {
        std::lock_guard<std::mutex> io(io_mutex_);
        transport_->connect(address_, timeout);
        raw_info = transport_->read(Channel::Info, timeout);
    }
    const LinkInfo link = transport_->link_info();
    DeviceInfo info = codec::decode_info(raw_info, link.address.empty() ? address_ : link.address);
    if (info.proto_version < protocol_version_min || info.proto_version > protocol_version_max) {
        throw ProtocolMismatch(protocol_version_min, protocol_version_max, info.proto_version);
    }
    if (!expect_serial.empty() && info.serial != expect_serial) {
        throw IdentityChanged("Expected serial " + expect_serial + ", got " + info.serial +
                              "; this is another ring.");
    }
    Bytes raw_status;
    {
        std::lock_guard<std::mutex> io(io_mutex_);
        raw_status = transport_->read(Channel::Status, timeout);
    }
    DeviceStatus status = codec::decode_status(raw_status);

    bool want_imu = false;
    bool want_touch = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const std::uint64_t boot = status.boot_id != 0 ? status.boot_id : info.boot_id;
        if (boot != 0) {
            clock_.set_boot(boot);  // A new boot resets the mapping; the same boot keeps it.
        } else {
            clock_.reset();
            clock_.clear_boot();
        }
        info_ = std::move(info);
        status_ = std::move(status);
        want_imu = stream_ != nullptr;
        want_touch = !touch_callbacks_.empty();
    }
    {
        std::lock_guard<std::mutex> io(io_mutex_);
        transport_->subscribe(Channel::Event);
        transport_->subscribe(Channel::Status);
        if (want_imu) {
            transport_->subscribe(Channel::Imu);
        }
        if (want_touch) {
            transport_->subscribe(Channel::Touch);
        }
    }
    bool late_touch = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ready_ = true;
        ++generation_;
        // A touch callback registered while we were subscribing saw
        // "not ready" and left the subscription to us.
        late_touch = !want_touch && !touch_callbacks_.empty();
    }
    cv_.notify_all();
    if (late_touch) {
        std::lock_guard<std::mutex> io(io_mutex_);
        transport_->subscribe(Channel::Touch);
    }
}

// --- ingress --------------------------------------------------------------

void Session::enqueue(Channel channel, Bytes data, double arrival) {
    {
        std::lock_guard<std::mutex> lock(in_mutex_);
        if (in_stop_) {
            return;
        }
        if (in_.size() >= ingress_capacity) {
            // Drop the oldest packet, never a link-loss marker.
            const auto oldest = std::find_if(in_.begin(), in_.end(),
                                             [](const Item& item) { return !item.link_lost; });
            if (oldest != in_.end()) {
                in_.erase(oldest);
                ingress_overflow_.fetch_add(1, std::memory_order_relaxed);
            }
        }
        Item item;
        item.channel = channel;
        item.data = std::move(data);
        item.arrival = arrival;
        in_.push_back(std::move(item));
    }
    in_cv_.notify_one();
}

void Session::enqueue_link_lost(const std::string& reason) {
    {
        std::lock_guard<std::mutex> lock(in_mutex_);
        if (in_stop_) {
            return;
        }
        Item item;
        item.link_lost = true;
        item.reason = reason.empty() ? "LINK_LOST" : reason;
        in_.push_back(std::move(item));
    }
    in_cv_.notify_one();
}

bool Session::next_item(Item& out) {
    std::unique_lock<std::mutex> lock(in_mutex_);
    in_cv_.wait(lock, [this] { return in_stop_ || !in_.empty(); });
    if (in_stop_) {
        return false;
    }
    out = std::move(in_.front());
    in_.pop_front();
    return true;
}

// --- receive thread -------------------------------------------------------

void Session::rx_loop() {
    std::exception_ptr fatal;
    for (;;) {
        Item item;
        bool lost = false;
        while (next_item(item)) {
            if (item.link_lost) {
                lost = true;
                break;
            }
            try {
                handle_packet(item);
            } catch (const std::exception& e) {
                log(LogLevel::Warning, std::string("Dropped a ") + to_string(item.channel) +
                                           " payload: " + e.what());
            }
        }
        if (!lost) {
            return;  // close() is tearing the session down.
        }

        std::string reason;
        bool deliberate = false;
        bool reconnect = false;
        bool closing = false;
        ReconnectPolicy policy;
        std::string serial;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            ready_ = false;
            deliberate = !disconnect_reason_.empty();
            reason = deliberate ? disconnect_reason_ : item.reason;
            fail_pending_locked(std::make_exception_ptr(
                Disconnected("Disconnected (" + reason + "); command was not retried.")));
            reconnect = options_.reconnect.enabled || reconnect_forced_;
            policy = options_.reconnect;
            closing = closing_;
            serial = info_.serial;
        }
        cv_.notify_all();
        ConnectionEvent event;
        event.kind = ConnectionEvent::Kind::Disconnected;
        event.reason = reason;
        publish_connection(event);
        if (closing || deliberate || !reconnect) {
            break;
        }

        bool reconnected = false;
        unsigned attempt = 0;
        for (;;) {
            ++attempt;
            if (policy.max_attempts && attempt > *policy.max_attempts) {
                fatal = std::make_exception_ptr(
                    Disconnected("Reconnect attempts exhausted; scan and connect again."));
                break;
            }
            event = ConnectionEvent{};
            event.kind = ConnectionEvent::Kind::Reconnecting;
            event.attempt = attempt;
            publish_connection(event);
            const double backoff =
                std::min(policy.max_backoff_s,
                         policy.initial_backoff_s * std::ldexp(1.0, static_cast<int>(std::min(
                                                                        attempt - 1, 20u))));
            {
                std::unique_lock<std::mutex> lock(mutex_);
                if (cv_.wait_for(lock, seconds(std::max(0.0, backoff)),
                                 [this] { return closing_; })) {
                    break;
                }
            }
            try {
                safe_disconnect();
                handshake(serial);
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    force_boundary_ = true;
                    restore_requested_ = true;
                }
                cv_.notify_all();
                reconnected = true;
                break;
            } catch (const IdentityChanged&) {
                fatal = std::current_exception();
                safe_disconnect();
                break;
            } catch (const ProtocolMismatch&) {
                fatal = std::current_exception();
                safe_disconnect();
                break;
            } catch (const std::exception& e) {
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    ready_ = false;
                }
                log(LogLevel::Warning,
                    "Reconnect " + std::to_string(attempt) + " failed: " + e.what());
            }
        }
        if (!reconnected) {
            break;
        }
    }

    // Terminal: the connection will not come back by itself.
    std::shared_ptr<StreamState> stream;
    std::exception_ptr error =
        fatal ? fatal : std::make_exception_ptr(Disconnected("Connection ended."));
    bool closing = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ready_ = false;
        terminal_ = true;
        terminal_error_ = error;
        stream = stream_;
        closing = closing_;
    }
    cv_.notify_all();
    if (stream) {
        {
            std::lock_guard<std::mutex> lock(stream->mutex);
            stream->active = false;
        }
        stream->queue.close(error);
    }
    if (fatal && !closing) {
        ConnectionEvent event;
        event.kind = ConnectionEvent::Kind::Failed;
        try {
            std::rethrow_exception(fatal);
        } catch (const std::exception& e) {
            event.reason = e.what();
        }
        publish_connection(event);
    }
}

void Session::handle_packet(Item& item) {
    switch (item.channel) {
        case Channel::Event:
            handle_event(item);
            break;
        case Channel::Status: {
            DeviceStatus status = codec::decode_status(item.data);
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (!clock_.set_boot(status.boot_id)) {
                    return;  // A delayed notification from a boot that is gone.
                }
                status_ = status;
            }
            publish(status_callbacks_, status);
            break;
        }
        case Channel::Imu:
            handle_imu(item);
            break;
        case Channel::Touch: {
            TouchFrame frame = codec::decode_touch(item.data);
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (!codec::stamp(frame, clock_, item.arrival)) {
                    return;
                }
            }
            publish(touch_callbacks_, frame);
            break;
        }
        case Channel::Command:
        case Channel::Info:
            break;  // Not notification channels.
    }
}

void Session::handle_event(const Item& item) {
    codec::Event event = codec::decode_event(item.data);
    if (const auto* ack = std::get_if<codec::Ack>(&event)) {
        bool matched = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const auto it = pending_.find(ack->req_id);
            if (it != pending_.end() && !it->second->ack) {
                it->second->ack = *ack;
                matched = true;
            }
        }
        if (matched) {
            cv_.notify_all();
        } else {
            log(LogLevel::Debug, "Late or unknown ack req_id=" + std::to_string(ack->req_id));
        }
        return;
    }
    const auto* applied = std::get_if<codec::ProfileApplied>(&event);
    const auto* time_reply = std::get_if<codec::TimeReply>(&event);
    if (applied != nullptr || time_reply != nullptr) {
        const std::uint32_t req_id = applied != nullptr ? applied->req_id : time_reply->req_id;
        const ReplyKind kind =
            applied != nullptr ? ReplyKind::ProfileApplied : ReplyKind::TimeReply;
        bool matched = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const auto it = pending_.find(req_id);
            if (it != pending_.end() && it->second->want == kind && !it->second->has_reply) {
                it->second->reply = event;
                it->second->reply_arrival = item.arrival;
                it->second->has_reply = true;
                matched = true;
            }
        }
        if (matched) {
            cv_.notify_all();
        } else {
            // Includes profile changes the ring made by itself (req_id 0).
            log(LogLevel::Debug, "Unmatched reply req_id=" + std::to_string(req_id));
        }
        return;
    }
    if (const auto* message = std::get_if<LogMessage>(&event)) {
        publish(log_callbacks_, *message);
    }
}

void Session::handle_imu(const Item& item) {
    ImuConfig config;
    bool qvar = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        config = status_.imu_config;
        qvar = info_.capabilities.qvar;
    }
    ImuBatch batch = codec::decode_imu(item.data, config, qvar);
    double wall_delta = 0.0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!codec::stamp(batch, clock_, item.arrival, force_boundary_)) {
            return;  // A delayed batch from a boot that is gone.
        }
        force_boundary_ = false;
        wall_delta = clock_.wall_delta();
    }
    std::lock_guard<std::recursive_mutex> dispatch(dispatch_mutex_);
    std::shared_ptr<StreamState> stream;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stream = stream_;
    }
    if (stream) {
        deliver_batch(*stream, std::move(batch), item.arrival + wall_delta);
    }
}

void Session::deliver_batch(StreamState& stream, ImuBatch batch, double arrival_wall) {
    CallbackList<ImuBatch> batch_callbacks;
    CallbackList<ImuSample> sample_callbacks;
    {
        std::lock_guard<std::mutex> lock(stream.mutex);
        stream.stats.add(batch, arrival_wall, monotonic_now());
        if (!batch.samples.empty() && batch.samples.back().orientation) {
            stream.latest_raw_orientation = batch.samples.back().orientation;
        }
        if (stream.tare.active()) {
            for (ImuSample& sample : batch.samples) {
                if (sample.orientation) {
                    sample.orientation = stream.tare.apply(*sample.orientation);
                }
            }
        }
        batch_callbacks = stream.batch_callbacks;
        sample_callbacks = stream.sample_callbacks;
    }
    if (!batch.samples.empty()) {
        stream.queue.set_latest(batch.samples.back());
    }
    invoke(batch_callbacks, batch);
    if (!sample_callbacks.empty()) {
        for (const ImuSample& sample : batch.samples) {
            invoke(sample_callbacks, sample);
        }
    }
    stream.queue.push(std::move(batch));
}

// --- worker thread --------------------------------------------------------

void Session::worker_loop() {
    for (;;) {
        bool restore_now = false;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait_for(lock, seconds(clock_refresh_s),
                         [this] { return closing_ || restore_requested_; });
            if (closing_) {
                return;
            }
            restore_now = restore_requested_;
            restore_requested_ = false;
        }
        if (!restore_now) {
            ensure_clock(false);
            continue;
        }
        try {
            ensure_clock(true);
            restore();
            ConnectionEvent event;
            event.kind = ConnectionEvent::Kind::Connected;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                event.serial = info_.serial;
                event.boot_id = clock_.boot_id();
            }
            publish_connection(event);
        } catch (const std::exception& e) {
            bool closing = false;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                closing = closing_;
            }
            if (!closing) {
                // Start over: drop the link and let the receive thread reconnect.
                log(LogLevel::Warning, std::string("Stream restoration failed: ") + e.what());
                safe_disconnect();
                enqueue_link_lost("RESTORE_FAILED");
            }
        }
    }
}

void Session::restore() {
    std::shared_ptr<StreamState> stream;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stream = stream_;
    }
    if (!stream) {
        return;
    }
    ImuConfig config;
    Profile profile;
    std::optional<CustomProfile> custom;
    {
        std::lock_guard<std::mutex> lock(stream->mutex);
        if (!stream->active) {
            return;
        }
        config = stream->config;
        profile = stream->profile;
        custom = stream->custom;
    }
    set_profile(profile, custom);
    set_imu_config(config);
    start_stream();
}

void Session::ensure_clock(bool force) {
    std::optional<double> age;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!options_.auto_clock_sync || clock_.boot_id() == 0 || !ready_) {
            return;
        }
        age = clock_.snapshot().age_s;
    }
    if (force || !age || *age > clock_refresh_s) {
        try {
            sync_clock();
        } catch (const std::exception& e) {
            // Best effort: without it timestamps fall back to the passive estimate.
            log(LogLevel::Warning,
                std::string("Automatic clock calibration unavailable: ") + e.what());
        }
    }
}

// --- callbacks ------------------------------------------------------------

template <typename... Args>
CallbackId Session::add_callback(CallbackList<Args...>& list,
                                 std::function<void(const Args&...)> fn) {
    if (!fn) {
        throw InvalidArgument("Callback must not be empty");
    }
    auto entry = std::make_shared<CallbackEntry<Args...>>();
    entry->fn = std::move(fn);
    std::lock_guard<std::mutex> lock(mutex_);
    entry->id = next_callback_id_++;
    list.push_back(entry);
    return entry->id;
}

template <typename... Args>
void Session::invoke(const CallbackList<Args...>& list, const Args&... args) {
    if (list.empty()) {
        return;
    }
    std::lock_guard<std::recursive_mutex> dispatch(dispatch_mutex_);
    DispatchScope scope(this);
    for (const auto& entry : list) {
        if (!entry->alive.load(std::memory_order_acquire)) {
            continue;
        }
        try {
            entry->fn(args...);
        } catch (const std::exception& e) {
            log(LogLevel::Error, std::string("Callback failed: ") + e.what());
        } catch (...) {
            log(LogLevel::Error, "Callback failed with an unknown exception");
        }
    }
}

template <typename... Args>
void Session::publish(const CallbackList<Args...>& list, const Args&... args) {
    // The snapshot is taken under the dispatch lock so that remove_callback,
    // which passes through that lock after unlinking, can promise that the
    // callback is not running and will not run again.
    std::lock_guard<std::recursive_mutex> dispatch(dispatch_mutex_);
    CallbackList<Args...> snapshot;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        snapshot = list;
    }
    invoke(snapshot, args...);
}

void Session::publish_connection(const ConnectionEvent& event) {
    publish(connection_callbacks_, event);
}

void Session::quiesce() {
    std::lock_guard<std::recursive_mutex> dispatch(dispatch_mutex_);
}

void Session::ensure_not_in_callback(const char* what) const {
    if (tls_dispatching == this) {
        throw Busy(std::string(what) +
                   " cannot be called from inside an SDK callback: it would wait for a reply "
                   "that only the calling thread can deliver. Hand the work to another thread.");
    }
}

CallbackId Session::add_touch(std::function<void(const TouchFrame&)> fn) {
    bool first = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        first = touch_callbacks_.empty();
    }
    const CallbackId id = add_callback(touch_callbacks_, std::move(fn));
    bool ready = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ready = ready_;
    }
    if (first && ready) {
        // While disconnected the next handshake subscribes instead.
        try {
            std::lock_guard<std::mutex> io(io_mutex_);
            transport_->subscribe(Channel::Touch);
        } catch (...) {
            remove_callback(id);
            throw;
        }
    }
    return id;
}

CallbackId Session::add_status(std::function<void(const DeviceStatus&)> fn) {
    return add_callback(status_callbacks_, std::move(fn));
}

CallbackId Session::add_connection(std::function<void(const ConnectionEvent&)> fn) {
    return add_callback(connection_callbacks_, std::move(fn));
}

CallbackId Session::add_log(std::function<void(const LogMessage&)> fn) {
    return add_callback(log_callbacks_, std::move(fn));
}

void Session::remove_callback(CallbackId id) {
    bool last_touch = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto erase = [id](auto& list) {
            for (auto it = list.begin(); it != list.end(); ++it) {
                if ((*it)->id == id) {
                    (*it)->alive.store(false, std::memory_order_release);
                    list.erase(it);
                    return true;
                }
            }
            return false;
        };
        if (erase(touch_callbacks_)) {
            last_touch = touch_callbacks_.empty();
        } else if (!erase(status_callbacks_) && !erase(connection_callbacks_)) {
            erase(log_callbacks_);
        }
    }
    quiesce();
    if (last_touch) {
        try {
            std::lock_guard<std::mutex> io(io_mutex_);
            transport_->unsubscribe(Channel::Touch);
        } catch (...) {
            // Not connected, or the link just dropped: nothing left to disable.
        }
    }
}

// --- simple queries -------------------------------------------------------

bool Session::is_connected() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return ready_;
}

DeviceInfo Session::info() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return info_;
}

DeviceStatus Session::cached_status() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return status_;
}

LinkInfo Session::link() const { return transport_->link_info(); }

DeviceStatus Session::status() {
    ensure_not_in_callback("status()");
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!ready_) {
            throw Disconnected("Ring is disconnected; wait for reconnection.");
        }
    }
    Bytes raw;
    {
        std::lock_guard<std::mutex> io(io_mutex_);
        raw = transport_->read(Channel::Status, to_ms(link_timeout(
                                                    as_seconds(options_.command_timeout))));
    }
    DeviceStatus status = codec::decode_status(raw);
    std::lock_guard<std::mutex> lock(mutex_);
    clock_.set_boot(status.boot_id);
    status_ = status;
    return status;
}

double Session::link_timeout(double minimum_s) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const double ci_s = status_.link.conn_interval_ms / 1000.0;
    if (!(ci_s > 0.0)) {
        return minimum_s;
    }
    // With peripheral latency the ring listens only every (latency + 1)
    // connection events while it has nothing to send. Allow that, two more
    // events for the acknowledgement and reply, and half a second of margin.
    return std::max(minimum_s, (static_cast<double>(status_.link.latency) + 3.0) * ci_s + 0.5);
}

ClockState Session::clock() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return clock_.snapshot();
}

// --- commands -------------------------------------------------------------

void Session::fail_pending_locked(const std::exception_ptr& error) {
    for (auto& entry : pending_) {
        if (!entry.second->error) {
            entry.second->error = error;
        }
    }
}

Session::CommandResult Session::command(const codec::Command& command, ReplyKind reply,
                                        double minimum_timeout_s) {
    const char* name = codec::command_name(command);
    ensure_not_in_callback(name);
    if (minimum_timeout_s < 0.0) {
        minimum_timeout_s = as_seconds(options_.command_timeout);
    }
    const double timeout = link_timeout(minimum_timeout_s);

    auto pending = std::make_shared<Pending>();
    pending->want = reply;
    std::uint32_t req_id = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!ready_) {
            throw Disconnected("Ring is not ready; wait for Connected before issuing commands.");
        }
        req_id_ += 1;
        if (req_id_ == 0) {
            req_id_ = 1;  // 0 marks replies nobody asked for.
        }
        req_id = req_id_;
        pending_[req_id] = pending;
    }
    Finally cleanup{[this, req_id] {
        std::lock_guard<std::mutex> lock(mutex_);
        pending_.erase(req_id);
    }};

    const Bytes payload = codec::encode_command(req_id, command);
    const double start = monotonic_now();
    const auto timed_out = [&] {
        char seconds_text[32];
        std::snprintf(seconds_text, sizeof(seconds_text), "%g", timeout);
        return Timeout(std::string(name) + " req_id=" + std::to_string(req_id) +
                       " timed out after " + seconds_text + " s; check the BLE link.");
    };
    const auto remaining = [&] {
        return seconds(std::max(0.001, timeout - (monotonic_now() - start)));
    };
    {
        std::lock_guard<std::mutex> io(io_mutex_);
        transport_->write(Channel::Command, payload, to_ms(timeout));
    }

    std::unique_lock<std::mutex> lock(mutex_);
    cv_.wait_for(lock, remaining(), [&] { return pending->ack || pending->error; });
    if (!pending->ack) {
        if (pending->error) {
            std::rethrow_exception(pending->error);
        }
        throw timed_out();
    }
    if (pending->ack->status != AckStatus::Ok) {
        throw CommandError(pending->ack->status, pending->ack->detail);
    }
    CommandResult result;
    result.start = start;
    if (reply != ReplyKind::None) {
        cv_.wait_for(lock, remaining(), [&] { return pending->has_reply || pending->error; });
        if (!pending->has_reply) {
            if (pending->error) {
                std::rethrow_exception(pending->error);
            }
            throw timed_out();
        }
        result.reply = pending->reply;
        result.arrived = pending->reply_arrival;
    }
    return result;
}

void Session::validate_imu_config(const ImuConfig& config) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const Capabilities& caps = info_.capabilities;
    if (!contains(caps.odr_hz, config.odr_hz) || !contains(caps.accel_fs_g, config.accel_fs_g) ||
        !contains(caps.gyro_fs_dps, config.gyro_fs_dps) || config.batch_size < caps.batch_min ||
        config.batch_size > caps.batch_max) {
        throw InvalidArgument("IMU configuration is outside info().capabilities");
    }
    if (config.orientation && !caps.orientation) {
        throw Unsupported("This ring does not provide orientation "
                          "(info().capabilities.orientation is false).");
    }
}

void Session::set_imu_config(const ImuConfig& config) {
    validate_imu_config(config);
    if (static_cast<double>(config.odr_hz) / static_cast<double>(config.batch_size) > 200.0) {
        log(LogLevel::Warning,
            "Notification rate exceeds 200/s; some host BLE stacks cannot keep up. "
            "Consider a larger batch_size.");
    }
    command(codec::SetImuConfig{config});
    std::shared_ptr<StreamState> stream;
    DeviceStatus status;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        status_.imu_config = config;
        status = status_;
        stream = stream_;
    }
    if (stream) {
        std::lock_guard<std::mutex> lock(stream->mutex);
        stream->config = config;
    }
    publish(status_callbacks_, status);
}

LinkParams Session::set_profile(Profile profile, const std::optional<CustomProfile>& custom) {
    codec::SetStreamProfile request;
    if (custom) {
        const CustomProfile& c = *custom;
        if (c.batch_size < 1 || c.batch_size > 12 || c.ci_min < 6 || c.ci_min > c.ci_max ||
            c.ci_max > 3200 || c.latency > 499 ||
            static_cast<std::uint64_t>(c.ci_max) * (c.latency + 1) * 2500 >= 6000000 ||
            (c.phy != 1 && c.phy != 2) || c.on_tx_full > 1 || c.buffer_ms > 1000 ||
            c.motion_gate_dps > 100) {
            throw InvalidArgument("Invalid custom profile");
        }
        profile = Profile::Custom;
        request.custom = c;
    } else if (profile == Profile::Custom) {
        throw InvalidArgument("Profile::Custom needs a CustomProfile");
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto& profiles = info_.capabilities.profiles;
        if (std::find(profiles.begin(), profiles.end(), profile) == profiles.end()) {
            throw InvalidArgument("Profile is not in info().capabilities");
        }
    }
    request.profile = profile;
    ensure_not_in_callback("set_profile()");
    CommandResult result;
    {
        std::lock_guard<std::mutex> one(profile_mutex_);
        result = command(request, ReplyKind::ProfileApplied);
    }
    const auto& applied = std::get<codec::ProfileApplied>(result.reply);
    LinkParams link;
    link.conn_interval_ms = static_cast<double>(applied.ci_actual) * 1.25;
    link.latency = applied.latency_actual;
    link.phy = applied.phy_actual;
    std::shared_ptr<StreamState> stream;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        status_.profile = profile;
        status_.link = link;
        stream = stream_;
    }
    if (stream) {
        // A reconnection restores the profile the stream is actually using.
        std::lock_guard<std::mutex> lock(stream->mutex);
        if (profile == Profile::Realtime || profile == Profile::Record) {
            stream->profile = profile;
            stream->custom.reset();
        } else if (profile == Profile::Custom) {
            stream->profile = profile;
            stream->custom = custom;
        }
    }
    if (profile == Profile::Realtime && link.conn_interval_ms >= 30.0) {
        char text[96];
        std::snprintf(text, sizeof(text),
                      "Host negotiated %g ms; realtime latency may be higher.",
                      link.conn_interval_ms);
        log(LogLevel::Warning, text);
    }
    return link;
}

void Session::start_stream() { command(codec::StartStream{}); }

void Session::stop_stream() { command(codec::StopStream{}); }

void Session::set_name(const std::string& name) {
    if (!valid_device_name(name)) {
        throw InvalidArgument("Device name must contain 1-26 bytes of printable UTF-8");
    }
    command(codec::SetDeviceName{name});
    std::lock_guard<std::mutex> lock(mutex_);
    info_.name = name;
}

TouchConfig Session::set_touch_config(const TouchConfig& config) {
    if (!(config.noise_floor < config.hold_threshold &&
          config.hold_threshold < config.enter_threshold && config.enter_threshold <= 255) ||
        config.release_ms > 250 || config.sensitivity > 3) {
        throw InvalidArgument("Require noise_floor < hold_threshold < enter_threshold <= 255; "
                              "release_ms 0..250; sensitivity 0..3");
    }
    const std::vector<std::int32_t>& offsets = config.electrode_sensitivity_offset;
    const std::vector<std::uint32_t>& gains = config.electrode_gain_pct;
    if (!offsets.empty()) {
        bool valid = offsets.size() == 6;
        for (const std::int32_t offset : offsets) {
            const std::int64_t level = static_cast<std::int64_t>(config.sensitivity) + offset;
            valid = valid && level >= 0 && level <= 3;
        }
        if (!valid) {
            throw InvalidArgument("electrode_sensitivity_offset: six values, each "
                                  "sensitivity + offset within 0..3");
        }
    }
    if (!gains.empty()) {
        bool valid = gains.size() == 6;
        for (const std::uint32_t gain : gains) {
            valid = valid && gain >= 25 && gain <= 400;
        }
        if (!valid) {
            throw InvalidArgument("electrode_gain_pct: six values within 25..400");
        }
    }
    if (!offsets.empty() || !gains.empty()) {
        std::uint32_t proto = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            proto = info_.proto_version;
        }
        // Such a ring would skip the fields it does not know and still
        // acknowledge.
        if (proto < electrode_tuning_proto) {
            throw Unsupported("Per-electrode touch tuning needs a ring with protocol 0.1.1 or "
                              "later (this one speaks " + format_protocol_version(proto) + ").");
        }
    }
    // A gain change recalibrates the touch controller and saves to flash
    // before the ring acknowledges.
    command(codec::SetTouchConfig{config}, ReplyKind::None,
            std::max(8.0, as_seconds(options_.command_timeout)));
    const DeviceStatus current = status();
    TouchConfig expected = config;
    if (current.touch_config) {
        // A list left empty in the request reads back as what the ring kept.
        if (offsets.empty()) {
            expected.electrode_sensitivity_offset =
                current.touch_config->electrode_sensitivity_offset;
        }
        if (gains.empty()) {
            expected.electrode_gain_pct = current.touch_config->electrode_gain_pct;
        }
    }
    if (!current.touch_config || *current.touch_config != expected) {
        throw CommandError(AckStatus::Invalid,
                           "Touch configuration readback differs; check firmware support");
    }
    publish(status_callbacks_, current);
    return *current.touch_config;
}

TouchConfig Session::recalibrate_touch() {
    // The touch controller takes a few seconds to come back from its reset.
    command(codec::RecalibrateTouch{}, ReplyKind::None,
            std::max(8.0, as_seconds(options_.command_timeout)));
    const DeviceStatus current = status();
    if (!current.touch_config) {
        throw CommandError(AckStatus::Invalid,
                           "The ring reports no touch configuration after recalibrating");
    }
    publish(status_callbacks_, current);
    return *current.touch_config;
}

void Session::set_power_policy(const PowerPolicy& policy) {
    if (policy.idle_timeout_s > 604800 || !(policy.wake_on_touch || policy.wake_on_motion)) {
        throw InvalidArgument(
            "idle_timeout_s must be 0..604800 and at least one wake source is required");
    }
    command(codec::SetPowerPolicy{policy});
}

// --- clock ----------------------------------------------------------------

ClockSync Session::sync_clock() {
    ensure_not_in_callback("sync_clock()");
    std::lock_guard<std::mutex> one(clock_sync_mutex_);
    std::uint64_t generation = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        clock_.set_syncing(true);
        generation = generation_;
    }
    try {
        std::vector<ClockProbe> probes;
        for (int i = 0; i < clock_probe_count; ++i) {
            CommandResult result;
            try {
                result = command(codec::GetDeviceTime{}, ReplyKind::TimeReply);
            } catch (const Timeout&) {
                if (!probes.empty()) {
                    break;  // Calibrate from what we have.
                }
                throw;
            }
            const auto& reply = std::get<codec::TimeReply>(result.reply);
            std::lock_guard<std::mutex> lock(mutex_);
            if (generation != generation_) {
                throw Disconnected("Connection changed during clock calibration");
            }
            if (reply.boot_id == 0 || reply.t_dev_tx_us == 0) {
                continue;
            }
            if (!clock_.set_boot(reply.boot_id)) {
                continue;
            }
            ClockProbe probe;
            probe.h0 = result.start;
            probe.h1 = result.arrived;
            probe.d2 = reply.t_dev_us;
            probe.d3 = reply.t_dev_tx_us;
            probe.boot_id = reply.boot_id;
            probes.push_back(probe);
        }
        if (probes.empty()) {
            throw Error("The ring did not return usable clock timestamps");
        }
        std::lock_guard<std::mutex> lock(mutex_);
        ClockSync sync = clock_.calibrate(probes);
        clock_.set_syncing(false);
        return sync;
    } catch (const std::exception& e) {
        std::lock_guard<std::mutex> lock(mutex_);
        clock_.set_error(e.what());
        clock_.set_syncing(false);
        throw;
    }
}

// --- IMU stream -----------------------------------------------------------

std::shared_ptr<StreamState> Session::start_imu(const StreamOptions& options) {
    ensure_not_in_callback("stream_imu()");
    if (options.profile != Profile::Realtime && options.profile != Profile::Record &&
        options.profile != Profile::Custom) {
        throw InvalidArgument("stream_imu() needs Profile::Realtime, Record or Custom");
    }
    if (options.profile == Profile::Custom && !options.custom) {
        throw InvalidArgument("Profile::Custom needs StreamOptions::custom");
    }
    if (options.profile != Profile::Custom && options.custom) {
        throw InvalidArgument("StreamOptions::custom needs Profile::Custom");
    }
    if (options.queue_capacity == 0) {
        throw InvalidArgument("StreamOptions::queue_capacity must be at least 1");
    }
    ImuConfig config;
    config.odr_hz = options.odr_hz;
    config.accel_fs_g = options.accel_fs_g;
    config.gyro_fs_dps = options.gyro_fs_dps;
    config.orientation = options.orientation;
    config.batch_size = options.batch_size != 0
                            ? options.batch_size
                            : options.profile == Profile::Record
                                  ? 12
                                  : options.profile == Profile::Custom ? options.custom->batch_size
                                                                       : 2;
    validate_imu_config(config);

    auto stream = std::make_shared<StreamState>(options.queue_capacity);
    stream->config = config;
    stream->profile = options.profile;
    stream->custom = options.custom;
    stream->idle_on_exit = options.idle_on_exit;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!ready_) {
            throw Disconnected("Ring is not ready; wait for Connected before starting a stream.");
        }
        if (stream_) {
            throw Busy("Only one IMU stream may own a Ring connection.");
        }
        stream->firmware_drops_base = status_.drops;
        stream_ = stream;
    }
    try {
        {
            std::lock_guard<std::mutex> io(io_mutex_);
            transport_->subscribe(Channel::Imu);
        }
        set_profile(options.profile, options.custom);
        set_imu_config(config);
        start_stream();
        std::lock_guard<std::mutex> lock(stream->mutex);
        stream->active = true;
    } catch (...) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stream_ == stream) {
                stream_.reset();
            }
        }
        quiesce();
        stream->queue.close();
        try {
            std::lock_guard<std::mutex> io(io_mutex_);
            transport_->unsubscribe(Channel::Imu);
        } catch (...) {
        }
        throw;
    }
    return stream;
}

void Session::stop_imu(const std::shared_ptr<StreamState>& stream) {
    {
        std::lock_guard<std::mutex> lock(stream->mutex);
        if (stream->stopped) {
            return;
        }
        stream->stopped = true;
        stream->active = false;
    }
    std::exception_ptr error;
    if (is_connected()) {
        try {
            stop_stream();
        } catch (...) {
            error = std::current_exception();
        }
    }
    bool owned = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        owned = stream_ == stream;
        if (owned) {
            stream_.reset();
        }
    }
    quiesce();  // No callback of this stream is running past this point.
    stream->queue.close();
    if (owned && stream->idle_on_exit) {
        // The ring falls back to IDLE by itself once no sensor notification
        // is enabled; asking for it makes the state explicit.
        try {
            {
                std::lock_guard<std::mutex> io(io_mutex_);
                transport_->unsubscribe(Channel::Imu);
            }
            bool touch_in_use = false;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                touch_in_use = !touch_callbacks_.empty();
            }
            if (!touch_in_use && is_connected()) {
                set_profile(Profile::Idle, std::nullopt);
            }
        } catch (...) {
            // Best effort, as on every exit path.
        }
    }
    if (error) {
        std::rethrow_exception(error);
    }
}

StreamStats Session::stream_stats(const StreamState& stream) const {
    StreamStats stats;
    std::uint32_t base = 0;
    {
        std::lock_guard<std::mutex> lock(stream.mutex);
        stats = stream.stats.snapshot(stream.queue.dropped() +
                                      ingress_overflow_.load(std::memory_order_relaxed));
        base = stream.firmware_drops_base;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    const std::uint64_t device_drops = status_.drops > base ? status_.drops - base : 0;
    stats.drops = std::max(stats.drops, device_drops);
    return stats;
}

void Session::add_batch_callback(StreamState& stream, std::function<void(const ImuBatch&)> fn) {
    if (!fn) {
        throw InvalidArgument("Callback must not be empty");
    }
    auto entry = std::make_shared<CallbackEntry<ImuBatch>>();
    entry->fn = std::move(fn);
    std::lock_guard<std::mutex> lock(stream.mutex);
    stream.batch_callbacks.push_back(std::move(entry));
}

void Session::add_sample_callback(StreamState& stream, std::function<void(const ImuSample&)> fn) {
    if (!fn) {
        throw InvalidArgument("Callback must not be empty");
    }
    auto entry = std::make_shared<CallbackEntry<ImuSample>>();
    entry->fn = std::move(fn);
    std::lock_guard<std::mutex> lock(stream.mutex);
    stream.sample_callbacks.push_back(std::move(entry));
}

// --- power ----------------------------------------------------------------

void Session::power_off(PowerAction action, const char* reason) {
    ensure_not_in_callback("Power commands");
    // Set before sending: the ring may drop the link before the caller's
    // thread runs again, and that loss must not start a reconnection.
    {
        std::lock_guard<std::mutex> lock(mutex_);
        disconnect_reason_ = reason;
    }
    try {
        command(codec::PowerCommand{action});
    } catch (...) {
        std::lock_guard<std::mutex> lock(mutex_);
        disconnect_reason_.clear();
        throw;
    }
}

RebootKind Session::reboot(RebootKind kind, std::chrono::milliseconds timeout) {
    ensure_not_in_callback("reboot()");
    std::uint64_t generation = 0;
    bool hard_on_battery = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        generation = generation_;
        hard_on_battery = info_.capabilities.hard_reset_on_battery;
        reconnect_forced_ = true;  // Reconnect even when the policy is off.
    }
    Finally restore_policy{[this] {
        std::lock_guard<std::mutex> lock(mutex_);
        reconnect_forced_ = false;
    }};

    bool hard = kind == RebootKind::Hard;
    if (hard && !hard_on_battery) {
        if (!status().battery.vin_present) {
            log(LogLevel::Warning, "Hard reset unavailable on battery; using soft reboot.");
            hard = false;
        }
    }
    try {
        command(codec::PowerCommand{hard ? PowerAction::RebootHard : PowerAction::RebootSoft});
    } catch (const CommandError& e) {
        if (!hard || e.status() != AckStatus::Unsupported) {
            throw;
        }
        log(LogLevel::Warning, "PMIC unavailable; using soft reboot.");
        hard = false;
        command(codec::PowerCommand{PowerAction::RebootSoft});
    }

    std::unique_lock<std::mutex> lock(mutex_);
    const bool done = cv_.wait_for(lock, timeout, [&] {
        return (generation_ != generation && ready_) || terminal_ || closing_;
    });
    if (generation_ != generation && ready_) {
        return hard ? RebootKind::Hard : RebootKind::Soft;
    }
    if (done && terminal_ && terminal_error_) {
        std::rethrow_exception(terminal_error_);
    }
    if (done) {
        throw Disconnected("Ring session closed.");
    }
    throw Timeout("Reboot did not reconnect in time; scan for the device.");
}

}  // namespace detail
}  // namespace synosdk
