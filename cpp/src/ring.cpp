// SPDX-License-Identifier: Apache-2.0
//
// Public handles. Everything of substance lives in detail::Session.
#include "synosdk/ring.hpp"

#include <utility>

#include "session.hpp"

namespace synosdk {

// --- ImuStream ------------------------------------------------------------

ImuStream::ImuStream(std::shared_ptr<detail::Session> session,
                     std::shared_ptr<detail::StreamState> state)
    : session_(std::move(session)), state_(std::move(state)) {}

ImuStream::ImuStream(ImuStream&& other) noexcept = default;

ImuStream& ImuStream::operator=(ImuStream&& other) noexcept {
    if (this != &other) {
        try {
            stop();
        } catch (...) {
        }
        session_ = std::move(other.session_);
        state_ = std::move(other.state_);
    }
    return *this;
}

ImuStream::~ImuStream() {
    try {
        stop();
    } catch (...) {
        // A destructor cannot report; stop() can.
    }
}

namespace {

detail::StreamState& require(const std::shared_ptr<detail::StreamState>& state) {
    if (!state) {
        throw InvalidArgument("This ImuStream was moved from");
    }
    return *state;
}

}  // namespace

std::optional<ImuSample> ImuStream::latest() const { return require(state_).queue.latest(); }

bool ImuStream::pop(ImuBatch& out, std::chrono::milliseconds timeout) {
    return require(state_).queue.pop(out, timeout);
}

void ImuStream::on_batch(std::function<void(const ImuBatch&)> callback) {
    session_->add_batch_callback(require(state_), std::move(callback));
}

void ImuStream::on_sample(std::function<void(const ImuSample&)> callback) {
    session_->add_sample_callback(require(state_), std::move(callback));
}

StreamStats ImuStream::stats() const { return session_->stream_stats(require(state_)); }

ImuConfig ImuStream::config() const {
    detail::StreamState& state = require(state_);
    std::lock_guard<std::mutex> lock(state.mutex);
    return state.config;
}

bool ImuStream::zero(ZeroMode mode) {
    detail::StreamState& state = require(state_);
    std::lock_guard<std::mutex> lock(state.mutex);
    if (!state.latest_raw_orientation) {
        return false;
    }
    state.tare.zero(*state.latest_raw_orientation, mode);
    return true;
}

void ImuStream::clear_zero() {
    detail::StreamState& state = require(state_);
    std::lock_guard<std::mutex> lock(state.mutex);
    state.tare.clear();
}

bool ImuStream::active() const {
    if (!state_) {
        return false;
    }
    std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->active;
}

void ImuStream::stop() {
    if (!state_) {
        return;
    }
    session_->stop_imu(state_);
}

// --- Ring -----------------------------------------------------------------

Ring::Ring(std::shared_ptr<detail::Session> session) : session_(std::move(session)) {}

Ring::Ring(Ring&& other) noexcept = default;

Ring& Ring::operator=(Ring&& other) noexcept {
    if (this != &other) {
        close();
        session_ = std::move(other.session_);
    }
    return *this;
}

Ring::~Ring() { close(); }

Ring Ring::connect(ConnectOptions options) {
    return Ring(detail::Session::open(std::move(options)));
}

std::vector<Advertisement> Ring::scan(std::chrono::milliseconds timeout,
                                      std::shared_ptr<Transport> transport) {
    if (!transport) {
        transport = make_default_transport();
    }
    return transport->scan(timeout);
}

detail::Session& Ring::session() const {
    if (!session_) {
        throw InvalidArgument("This Ring was moved from");
    }
    return *session_;
}

void Ring::close() noexcept {
    if (session_) {
        session_->close();
    }
}

bool Ring::is_connected() const { return session_ && session_->is_connected(); }

DeviceInfo Ring::info() const { return session().info(); }

DeviceStatus Ring::status() { return session().status(); }

DeviceStatus Ring::cached_status() const { return session().cached_status(); }

LinkInfo Ring::link() const { return session().link(); }

CallbackId Ring::on_touch(std::function<void(const TouchFrame&)> callback) {
    return session().add_touch(std::move(callback));
}

CallbackId Ring::on_status(std::function<void(const DeviceStatus&)> callback) {
    return session().add_status(std::move(callback));
}

CallbackId Ring::on_connection(std::function<void(const ConnectionEvent&)> callback) {
    return session().add_connection(std::move(callback));
}

CallbackId Ring::on_log(std::function<void(const LogMessage&)> callback) {
    return session().add_log(std::move(callback));
}

void Ring::remove_callback(CallbackId id) { session().remove_callback(id); }

ImuStream Ring::stream_imu(StreamOptions options) {
    session();
    return ImuStream(session_, session_->start_imu(options));
}

void Ring::set_imu_config(const ImuConfig& config) { session().set_imu_config(config); }

LinkParams Ring::set_profile(Profile profile) {
    return session().set_profile(profile, std::nullopt);
}

LinkParams Ring::set_profile(const CustomProfile& custom) {
    return session().set_profile(Profile::Custom, custom);
}

void Ring::start_stream() { session().start_stream(); }

void Ring::stop_stream() { session().stop_stream(); }

void Ring::set_name(const std::string& name) { session().set_name(name); }

TouchConfig Ring::set_touch_config(const TouchConfig& config) {
    return session().set_touch_config(config);
}

TouchConfig Ring::recalibrate_touch() { return session().recalibrate_touch(); }

void Ring::set_power_policy(const PowerPolicy& policy) { session().set_power_policy(policy); }

double Ring::link_timeout(double minimum_s) const { return session().link_timeout(minimum_s); }

ClockSync Ring::sync_clock() { return session().sync_clock(); }

ClockState Ring::clock() const { return session().clock(); }

void Ring::standby(ConfirmDeviceOff) { session().power_off(PowerAction::Standby, "STANDBY"); }

void Ring::ship(ConfirmDeviceOff) { session().power_off(PowerAction::Ship, "SHIP"); }

RebootKind Ring::reboot(ConfirmDeviceOff, RebootKind kind, std::chrono::milliseconds timeout) {
    return session().reboot(kind, timeout);
}

}  // namespace synosdk
