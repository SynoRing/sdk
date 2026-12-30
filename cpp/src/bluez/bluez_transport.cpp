// SPDX-License-Identifier: Apache-2.0
//
// BlueZ backend. See bluez_transport.hpp.
//
// Threading: an sd-bus connection may only be used by one thread at a time,
// so every sd-bus call in this file is made with `bus_mutex` held. A loop
// thread owns the connection's I/O: it runs sd_bus_process() under the mutex
// and sleeps in poll() without it. Blocking operations queue an asynchronous
// method call, wake the loop, and wait on a condition variable for the reply
// callback, a timeout, or a cancellation by disconnect().
//
// Lock order: bus_mutex -> wait_mutex, bus_mutex -> info_mutex,
// bus_mutex -> (Transport listener). Never the other way round. Packets and
// link-loss reports are therefore handed to the listener on the loop thread
// with bus_mutex held: the listener must not call back into the transport
// (the session only queues what it is given).
//
// STATUS: written against the documented sd-bus and BlueZ D-Bus interfaces on
// a machine without libsystemd. It has not been compiled against the real
// headers and has never talked to bluetoothd or a ring. See cpp/README.md.
//
// D-Bus API used (BlueZ 5, doc/org.bluez.*.rst):
//   org.freedesktop.DBus.ObjectManager  GetManagedObjects, InterfacesRemoved
//   org.bluez.Adapter1                  SetDiscoveryFilter, StartDiscovery, StopDiscovery
//   org.bluez.Device1                   Connect, Disconnect; Connected, ServicesResolved
//   org.bluez.GattCharacteristic1       ReadValue, WriteValue, StartNotify, StopNotify;
//                                       PropertiesChanged("Value") carries notifications
#include "bluez/bluez_transport.hpp"

#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

#include <systemd/sd-bus.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <thread>
#include <utility>

#include "log.hpp"
#include "synosdk/errors.hpp"

namespace synosdk {
namespace bluez {

namespace {

using std::chrono::milliseconds;
using std::chrono::steady_clock;

constexpr const char* bluez_name = "org.bluez";
constexpr const char* adapter_iface = "org.bluez.Adapter1";
constexpr const char* device_iface = "org.bluez.Device1";
constexpr const char* characteristic_iface = "org.bluez.GattCharacteristic1";
constexpr const char* object_manager_iface = "org.freedesktop.DBus.ObjectManager";

constexpr milliseconds scan_poll_interval{250};
constexpr milliseconds resolve_poll_interval{100};
constexpr milliseconds housekeeping_timeout{5000};
constexpr milliseconds notify_timeout{10000};

const Channel all_channels[] = {Channel::Imu,   Channel::Status, Channel::Command,
                                Channel::Event, Channel::Touch,  Channel::Info};

std::string lower(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}

bool starts_with(const std::string& text, const std::string& prefix) {
    return text.size() >= prefix.size() && text.compare(0, prefix.size(), prefix) == 0;
}

/// Throw when an sd-bus function reports an error (a negative errno).
void check(int r, const char* what) {
    if (r < 0) {
        throw TransportError(std::string("sd-bus: ") + what + " failed: " + std::strerror(-r));
    }
}

// --- D-Bus property bags ------------------------------------------------------

/// The property values this backend cares about, by D-Bus type.
struct Properties {
    std::map<std::string, std::string> strings;  // 's' and 'o'
    std::map<std::string, bool> bools;           // 'b'
    std::map<std::string, std::int64_t> integers;  // 'y' 'n' 'q' 'i' 'u'
    std::map<std::string, std::vector<std::string>> string_lists;  // "as"
    std::map<std::string, Bytes> byte_arrays;    // "ay"

    std::string string(const std::string& name) const {
        const auto it = strings.find(name);
        return it == strings.end() ? std::string() : it->second;
    }
    bool flag(const std::string& name) const {
        const auto it = bools.find(name);
        return it != bools.end() && it->second;
    }
    std::optional<std::int64_t> integer(const std::string& name) const {
        const auto it = integers.find(name);
        if (it == integers.end()) {
            return std::nullopt;
        }
        return it->second;
    }
};

struct Object {
    std::string path;
    std::map<std::string, Properties> interfaces;

    const Properties* interface(const char* name) const {
        const auto it = interfaces.find(name);
        return it == interfaces.end() ? nullptr : &it->second;
    }
};

using Objects = std::vector<Object>;

template <typename T>
std::int64_t read_integer(sd_bus_message* m, char type) {
    T value = 0;
    check(sd_bus_message_read_basic(m, type, &value), "read integer");
    return static_cast<std::int64_t>(value);
}

/// Read one variant (the message is positioned at it) into `out[name]`.
/// Types this backend has no use for are skipped.
void read_variant(sd_bus_message* m, const std::string& name, Properties& out) {
    char type = 0;
    const char* contents = nullptr;
    check(sd_bus_message_peek_type(m, &type, &contents), "peek variant");
    const std::string signature = (type == 'v' && contents != nullptr) ? contents : "";

    const bool scalar = signature.size() == 1 && std::strchr("sobynqiu", signature[0]) != nullptr;
    if (!scalar && signature != "as" && signature != "ay") {
        check(sd_bus_message_skip(m, "v"), "skip variant");
        return;
    }

    check(sd_bus_message_enter_container(m, 'v', signature.c_str()), "enter variant");
    if (signature == "s" || signature == "o") {
        const char* value = nullptr;
        check(sd_bus_message_read_basic(m, signature[0], &value), "read string");
        out.strings[name] = value != nullptr ? value : "";
    } else if (signature == "b") {
        int value = 0;  // sd-bus stores a D-Bus boolean in an int.
        check(sd_bus_message_read_basic(m, 'b', &value), "read boolean");
        out.bools[name] = value != 0;
    } else if (signature == "y") {
        out.integers[name] = read_integer<std::uint8_t>(m, 'y');
    } else if (signature == "n") {
        out.integers[name] = read_integer<std::int16_t>(m, 'n');
    } else if (signature == "q") {
        out.integers[name] = read_integer<std::uint16_t>(m, 'q');
    } else if (signature == "i") {
        out.integers[name] = read_integer<std::int32_t>(m, 'i');
    } else if (signature == "u") {
        out.integers[name] = read_integer<std::uint32_t>(m, 'u');
    } else if (signature == "as") {
        std::vector<std::string>& list = out.string_lists[name];
        list.clear();
        check(sd_bus_message_enter_container(m, 'a', "s"), "enter string array");
        for (;;) {
            const char* item = nullptr;
            const int r = sd_bus_message_read_basic(m, 's', &item);
            check(r, "read string array");
            if (r == 0) {
                break;
            }
            list.emplace_back(item != nullptr ? item : "");
        }
        check(sd_bus_message_exit_container(m), "exit string array");
    } else {  // "ay"
        const void* data = nullptr;
        std::size_t size = 0;
        check(sd_bus_message_read_array(m, 'y', &data, &size), "read byte array");
        const auto* bytes = static_cast<const std::uint8_t*>(data);
        out.byte_arrays[name] = size > 0 ? Bytes(bytes, bytes + size) : Bytes();
    }
    check(sd_bus_message_exit_container(m), "exit variant");
}

/// Read an `a{sv}` property dictionary.
void read_properties(sd_bus_message* m, Properties& out) {
    check(sd_bus_message_enter_container(m, 'a', "{sv}"), "enter properties");
    for (;;) {
        const int r = sd_bus_message_enter_container(m, 'e', "sv");
        check(r, "enter property");
        if (r == 0) {
            break;
        }
        const char* name = nullptr;
        check(sd_bus_message_read_basic(m, 's', &name), "read property name");
        read_variant(m, name != nullptr ? name : "", out);
        check(sd_bus_message_exit_container(m), "exit property");
    }
    check(sd_bus_message_exit_container(m), "exit properties");
}

/// Read the reply of GetManagedObjects: `a{oa{sa{sv}}}`.
void read_objects(sd_bus_message* m, Objects& out) {
    check(sd_bus_message_enter_container(m, 'a', "{oa{sa{sv}}}"), "enter objects");
    for (;;) {
        int r = sd_bus_message_enter_container(m, 'e', "oa{sa{sv}}");
        check(r, "enter object");
        if (r == 0) {
            break;
        }
        Object object;
        const char* path = nullptr;
        check(sd_bus_message_read_basic(m, 'o', &path), "read object path");
        object.path = path != nullptr ? path : "";
        check(sd_bus_message_enter_container(m, 'a', "{sa{sv}}"), "enter interfaces");
        for (;;) {
            r = sd_bus_message_enter_container(m, 'e', "sa{sv}");
            check(r, "enter interface");
            if (r == 0) {
                break;
            }
            const char* interface = nullptr;
            check(sd_bus_message_read_basic(m, 's', &interface), "read interface name");
            read_properties(m, object.interfaces[interface != nullptr ? interface : ""]);
            check(sd_bus_message_exit_container(m), "exit interface");
        }
        check(sd_bus_message_exit_container(m), "exit interfaces");
        check(sd_bus_message_exit_container(m), "exit object");
        out.push_back(std::move(object));
    }
    check(sd_bus_message_exit_container(m), "exit objects");
}

const Object* find_object(const Objects& objects, const std::string& path) {
    for (const Object& object : objects) {
        if (object.path == path) {
            return &object;
        }
    }
    return nullptr;
}

/// Whether a Device1 object is a SynoRing on `adapter`: it must list the
/// SynoRing service UUID. The device name plays no part.
bool is_ring(const Properties& device, const std::string& adapter) {
    if (device.string("Adapter") != adapter) {
        return false;
    }
    const auto uuids = device.string_lists.find("UUIDs");
    if (uuids == device.string_lists.end()) {
        return false;
    }
    for (const std::string& uuid : uuids->second) {
        if (lower(uuid) == service_uuid) {
            return true;
        }
    }
    return false;
}

std::uint64_t monotonic_usec() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<std::uint64_t>(ts.tv_sec) * 1000000u +
           static_cast<std::uint64_t>(ts.tv_nsec) / 1000u;
}

/// Outcome of one D-Bus method call.
struct Reply {
    bool ok = false;
    std::string error_name;     // D-Bus error name when !ok
    std::string error_message;

    bool is(const char* name) const { return error_name == name; }
    std::string text() const { return error_name + ": " + error_message; }
};

}  // namespace

// --- implementation -------------------------------------------------------------

struct BluezTransport::Impl {
    using Build = std::function<void(sd_bus_message*)>;
    using Parse = std::function<void(sd_bus_message*)>;

    /// One method call in flight. Lives on the caller's stack; the reply
    /// callback can only run while the caller still owns `slot`.
    struct Call {
        Impl* impl = nullptr;
        const Parse* parse = nullptr;
        sd_bus_slot* slot = nullptr;  // guarded by bus_mutex
        bool done = false;            // guarded by wait_mutex, like the reply
        Reply reply;
    };

    explicit Impl(BluezTransport& transport, std::string adapter)
        : owner(transport), adapter_name(std::move(adapter)) {}

    BluezTransport& owner;
    const std::string adapter_name;

    // The connection and everything its callbacks touch.
    std::mutex bus_mutex;
    sd_bus* bus = nullptr;
    bool bus_failed = false;
    bool stop = false;
    std::thread loop;
    int wake_fd[2] = {-1, -1};
    sd_bus_slot* owner_slot = nullptr;       // NameOwnerChanged for org.bluez
    sd_bus_slot* removed_slot = nullptr;     // ObjectManager.InterfacesRemoved
    sd_bus_slot* properties_slot = nullptr;  // PropertiesChanged below the device
    std::string device_path;                 // empty = no link being managed
    bool link_up = false;                    // connect() completed, no loss seen
    std::map<std::string, Channel> channel_by_path;
    std::map<Channel, std::string> path_by_channel;
    std::set<Channel> subscribed;

    // Waiting for replies; cancellation.
    std::mutex wait_mutex;
    std::condition_variable wait_cv;
    std::uint64_t cancel_epoch = 0;  // bumped by disconnect()
    bool bus_dead = false;

    // What link_info() reports.
    mutable std::mutex info_mutex;
    LinkInfo info;
    std::map<std::string, int> last_rssi;  // by lowercase address, from discovery

    // --- connection and loop thread -----------------------------------------

    void wake() {
        if (wake_fd[1] >= 0) {
            const char byte = 1;
            // A full pipe already guarantees a wake-up.
            const ssize_t ignored = ::write(wake_fd[1], &byte, 1);
            (void)ignored;
        }
    }

    /// Stop the loop thread and release the connection. Not thread-safe
    /// against concurrent operations; used by ensure_bus() and the destructor.
    void close_bus() {
        {
            std::lock_guard<std::mutex> lock(bus_mutex);
            stop = true;
        }
        wake();
        if (loop.joinable()) {
            loop.join();
        }
        std::lock_guard<std::mutex> lock(bus_mutex);
        properties_slot = sd_bus_slot_unref(properties_slot);
        removed_slot = sd_bus_slot_unref(removed_slot);
        owner_slot = sd_bus_slot_unref(owner_slot);
        if (bus != nullptr) {
            bus = sd_bus_flush_close_unref(bus);
        }
        for (int& fd : wake_fd) {
            if (fd >= 0) {
                ::close(fd);
                fd = -1;
            }
        }
        device_path.clear();
        link_up = false;
        channel_by_path.clear();
        path_by_channel.clear();
        subscribed.clear();
        stop = false;
    }

    /// Open the system bus and start the loop thread if that has not happened
    /// yet, or again after the connection to the bus was lost.
    void ensure_bus() {
        {
            std::lock_guard<std::mutex> lock(bus_mutex);
            if (bus != nullptr && !bus_failed) {
                return;
            }
        }
        close_bus();
        std::lock_guard<std::mutex> lock(bus_mutex);
        bus_failed = false;
        {
            std::lock_guard<std::mutex> wait_lock(wait_mutex);
            bus_dead = false;
        }
        if (::pipe(wake_fd) != 0) {
            wake_fd[0] = wake_fd[1] = -1;
            throw TransportError(std::string("pipe() failed: ") + std::strerror(errno));
        }
        for (const int fd : wake_fd) {
            ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL) | O_NONBLOCK);
            ::fcntl(fd, F_SETFD, ::fcntl(fd, F_GETFD) | FD_CLOEXEC);
        }
        int r = sd_bus_open_system(&bus);
        if (r < 0) {
            bus = nullptr;
            throw TransportError(std::string("Cannot connect to the D-Bus system bus: ") +
                                 std::strerror(-r));
        }
        // Losing bluetoothd or the device object means losing the link, even
        // if no Connected=false is ever signalled.
        r = sd_bus_add_match(bus, &owner_slot,
                             "type='signal',sender='org.freedesktop.DBus',"
                             "interface='org.freedesktop.DBus',member='NameOwnerChanged',"
                             "arg0='org.bluez'",
                             &Impl::on_name_owner_changed, this);
        if (r >= 0) {
            r = sd_bus_add_match(bus, &removed_slot,
                                 "type='signal',sender='org.bluez',"
                                 "interface='org.freedesktop.DBus.ObjectManager',"
                                 "member='InterfacesRemoved'",
                                 &Impl::on_interfaces_removed, this);
        }
        if (r < 0) {
            owner_slot = sd_bus_slot_unref(owner_slot);
            removed_slot = sd_bus_slot_unref(removed_slot);
            bus = sd_bus_flush_close_unref(bus);
            throw TransportError(std::string("Cannot subscribe to D-Bus signals: ") +
                                 std::strerror(-r));
        }
        loop = std::thread([this] { run_loop(); });
    }

    void run_loop() {
        for (;;) {
            pollfd fds[2] = {};
            int poll_ms = 1000;  // Upper bound; also covers a missed wake-up.
            {
                std::lock_guard<std::mutex> lock(bus_mutex);
                if (stop) {
                    return;
                }
                int r = 0;
                // Bounded, so that callers waiting for the mutex get a turn.
                for (int i = 0; i < 64; ++i) {
                    r = sd_bus_process(bus, nullptr);
                    if (r <= 0) {
                        break;
                    }
                }
                if (r < 0) {
                    fail_bus_locked(std::string("sd_bus_process: ") + std::strerror(-r));
                    return;
                }
                const int fd = sd_bus_get_fd(bus);
                const int events = sd_bus_get_events(bus);
                if (fd < 0 || events < 0) {
                    fail_bus_locked("the D-Bus connection is closed");
                    return;
                }
                fds[0].fd = fd;
                fds[0].events = static_cast<short>(events);
                if (r > 0) {
                    poll_ms = 0;  // More messages are queued.
                } else {
                    std::uint64_t until = 0;
                    if (sd_bus_get_timeout(bus, &until) >= 0 && until != UINT64_MAX) {
                        const std::uint64_t now = monotonic_usec();
                        const std::uint64_t wait_ms = until <= now ? 0 : (until - now + 999) / 1000;
                        poll_ms = static_cast<int>(std::min<std::uint64_t>(wait_ms, 1000));
                    }
                }
            }
            fds[1].fd = wake_fd[0];
            fds[1].events = POLLIN;
            const int ready = ::poll(fds, 2, poll_ms);
            if (ready > 0 && (fds[1].revents & POLLIN) != 0) {
                char drain[64];
                while (::read(wake_fd[0], drain, sizeof drain) > 0) {
                }
            }
        }
    }

    /// The connection to the bus itself is gone. Called on the loop thread
    /// with bus_mutex held.
    void fail_bus_locked(const std::string& reason) {
        detail::log(LogLevel::Error, "BlueZ backend: " + reason);
        bus_failed = true;
        {
            std::lock_guard<std::mutex> lock(wait_mutex);
            bus_dead = true;
        }
        wait_cv.notify_all();
        link_lost_locked("TRANSPORT_FAILED");
    }

    /// Report an unexpected loss of an established link, once. bus_mutex held.
    void link_lost_locked(const char* reason) {
        if (!link_up) {
            return;
        }
        link_up = false;
        subscribed.clear();
        {
            std::lock_guard<std::mutex> lock(info_mutex);
            info.connected = false;
        }
        owner.notify_link_lost(reason);
    }

    // --- signal handlers (loop thread, bus_mutex held) -------------------------

    static int on_properties_changed(sd_bus_message* m, void* userdata, sd_bus_error*) {
        Impl* self = static_cast<Impl*>(userdata);
        try {
            self->properties_changed(m);
        } catch (const std::exception& e) {
            detail::log(LogLevel::Warning,
                        std::string("BlueZ backend: ignoring a malformed signal: ") + e.what());
        } catch (...) {
        }
        return 0;
    }

    void properties_changed(sd_bus_message* m) {
        const char* raw_path = sd_bus_message_get_path(m);
        if (raw_path == nullptr || device_path.empty()) {
            return;
        }
        const std::string path = raw_path;
        const char* interface = nullptr;
        check(sd_bus_message_read_basic(m, 's', &interface), "read interface");
        if (interface == nullptr) {
            return;
        }
        if (std::strcmp(interface, characteristic_iface) == 0) {
            const auto channel = channel_by_path.find(path);
            if (channel == channel_by_path.end() || subscribed.count(channel->second) == 0) {
                return;  // Not ours, or a value change caused by ReadValue.
            }
            const double arrival = monotonic_now();
            Properties changed;
            read_properties(m, changed);
            const auto value = changed.byte_arrays.find("Value");
            if (value != changed.byte_arrays.end() && link_up) {
                owner.deliver(channel->second, std::move(value->second), arrival);
            }
        } else if (std::strcmp(interface, device_iface) == 0 && path == device_path) {
            Properties changed;
            read_properties(m, changed);
            const auto connected = changed.bools.find("Connected");
            if (connected != changed.bools.end() && !connected->second) {
                link_lost_locked("LINK_LOST");
            }
        }
    }

    static int on_interfaces_removed(sd_bus_message* m, void* userdata, sd_bus_error*) {
        Impl* self = static_cast<Impl*>(userdata);
        const char* path = nullptr;
        if (sd_bus_message_read_basic(m, 'o', &path) >= 0 && path != nullptr &&
            !self->device_path.empty() && self->device_path == path) {
            self->link_lost_locked("LINK_LOST");
        }
        return 0;
    }

    static int on_name_owner_changed(sd_bus_message* m, void* userdata, sd_bus_error*) {
        Impl* self = static_cast<Impl*>(userdata);
        const char* name = nullptr;
        const char* old_owner = nullptr;
        const char* new_owner = nullptr;
        if (sd_bus_message_read(m, "sss", &name, &old_owner, &new_owner) >= 0 &&
            new_owner != nullptr && new_owner[0] == '\0') {
            self->link_lost_locked("BLUETOOTHD_STOPPED");
        }
        return 0;
    }

    // --- method calls -----------------------------------------------------------

    static int on_reply(sd_bus_message* m, void* userdata, sd_bus_error*) {
        Call* call = static_cast<Call*>(userdata);
        Reply reply;
        try {
            if (sd_bus_message_is_method_error(m, nullptr) > 0) {
                const sd_bus_error* error = sd_bus_message_get_error(m);
                reply.error_name = (error != nullptr && error->name != nullptr)
                                       ? error->name
                                       : "org.freedesktop.DBus.Error.Failed";
                reply.error_message =
                    (error != nullptr && error->message != nullptr) ? error->message : "";
            } else {
                if (call->parse != nullptr && *call->parse) {
                    (*call->parse)(m);
                }
                reply.ok = true;
            }
        } catch (const std::exception& e) {
            reply.ok = false;
            reply.error_name = "synosdk.Error.MalformedReply";
            reply.error_message = e.what();
        } catch (...) {
            reply.ok = false;
            reply.error_name = "synosdk.Error.MalformedReply";
        }
        Impl* self = call->impl;
        {
            std::lock_guard<std::mutex> lock(self->wait_mutex);
            call->reply = std::move(reply);
            call->done = true;
        }
        self->wait_cv.notify_all();
        return 1;
    }

    std::uint64_t epoch() {
        std::lock_guard<std::mutex> lock(wait_mutex);
        return cancel_epoch;
    }

    /// Call `interface.member` on a BlueZ object and wait for the reply.
    /// `build` appends the arguments; `parse` reads the reply (on the loop
    /// thread). With `cancel` set, a disconnect() after that epoch aborts the
    /// wait with `Disconnected`. Throws `Timeout` when no reply arrives.
    Reply invoke(const std::string& what, const std::string& path, const char* interface,
                 const char* member, const Build& build, const Parse& parse, milliseconds timeout,
                 const std::uint64_t* cancel) {
        if (timeout < milliseconds(1)) {
            timeout = milliseconds(1);
        }
        Call call;
        call.impl = this;
        call.parse = &parse;
        {
            std::lock_guard<std::mutex> lock(bus_mutex);
            if (bus == nullptr || bus_failed) {
                throw TransportError("The connection to the D-Bus system bus was lost.");
            }
            sd_bus_message* m = nullptr;
            try {
                check(sd_bus_message_new_method_call(bus, &m, bluez_name, path.c_str(), interface,
                                                     member),
                      "new_method_call");
                if (build) {
                    build(m);
                }
                check(sd_bus_call_async(bus, &call.slot, m, &Impl::on_reply, &call,
                                        static_cast<std::uint64_t>(timeout.count()) * 1000u),
                      "call_async");
            } catch (...) {
                sd_bus_message_unref(m);
                throw;
            }
            sd_bus_message_unref(m);
        }
        wake();

        bool cancelled = false;
        bool dead = false;
        {
            std::unique_lock<std::mutex> lock(wait_mutex);
            // sd-bus reports the timeout itself (as an error reply); the extra
            // margin only matters if the loop thread is stuck.
            wait_cv.wait_for(lock, timeout + milliseconds(500), [&] {
                return call.done || bus_dead || (cancel != nullptr && cancel_epoch != *cancel);
            });
            cancelled = !call.done && cancel != nullptr && cancel_epoch != *cancel;
            dead = !call.done && bus_dead;
        }
        {
            // Dropping the slot cancels a reply that is still to come, and
            // because callbacks run under bus_mutex, none is running now.
            std::lock_guard<std::mutex> lock(bus_mutex);
            call.slot = sd_bus_slot_unref(call.slot);
        }
        std::lock_guard<std::mutex> lock(wait_mutex);
        if (call.done) {
            if (!call.reply.ok && (call.reply.is("org.freedesktop.DBus.Error.NoReply") ||
                                   call.reply.is("org.freedesktop.DBus.Error.Timeout") ||
                                   call.reply.is("org.freedesktop.DBus.Error.TimedOut"))) {
                throw Timeout(what + " timed out.");
            }
            return call.reply;
        }
        if (cancelled) {
            throw Disconnected("Disconnected while waiting for: " + what + ".");
        }
        if (dead) {
            throw TransportError("The connection to the D-Bus system bus was lost.");
        }
        throw Timeout(what + " timed out.");
    }

    /// Turn a failed reply into the exception the transport contract asks for.
    [[noreturn]] void raise(const std::string& what, const Reply& reply) {
        const std::string detail = what + " failed: " + reply.text();
        if (reply.is("org.freedesktop.DBus.Error.ServiceUnknown") ||
            reply.is("org.freedesktop.DBus.Error.NameHasNoOwner")) {
            throw TransportError("BlueZ is not running (org.bluez is not on the system bus). " +
                                 detail);
        }
        if (reply.is("org.freedesktop.DBus.Error.AccessDenied")) {
            throw TransportError(
                "Not allowed to use BlueZ over D-Bus (check the bluetooth group or the D-Bus "
                "policy for org.bluez). " +
                detail);
        }
        if (reply.is("org.bluez.Error.NotConnected") ||
            reply.is("org.freedesktop.DBus.Error.UnknownObject") ||
            reply.error_message.find("Not connected") != std::string::npos) {
            throw Disconnected(detail);
        }
        if (reply.is("org.bluez.Error.NotReady")) {
            throw TransportError("The Bluetooth adapter is not ready (powered off?). " + detail);
        }
        throw TransportError(detail);
    }

    /// Sleep, but wake up and throw if disconnect() is called.
    void pause(milliseconds duration, std::uint64_t cancel, const char* what) {
        std::unique_lock<std::mutex> lock(wait_mutex);
        wait_cv.wait_for(lock, duration, [&] { return cancel_epoch != cancel || bus_dead; });
        if (cancel_epoch != cancel) {
            throw Disconnected(std::string("Disconnected while ") + what + ".");
        }
        if (bus_dead) {
            throw TransportError("The connection to the D-Bus system bus was lost.");
        }
    }

    Objects managed_objects(std::uint64_t cancel) {
        Objects objects;
        const Parse parse = [&objects](sd_bus_message* m) { read_objects(m, objects); };
        const Reply reply = invoke("Listing BlueZ objects", "/", object_manager_iface,
                                   "GetManagedObjects", {}, parse, housekeeping_timeout, &cancel);
        if (!reply.ok) {
            raise("Listing BlueZ objects", reply);
        }
        return objects;
    }

    /// Object path of the adapter to use.
    std::string select_adapter(const Objects& objects) const {
        const std::string wanted = adapter_name.empty() ? "" : "/org/bluez/" + adapter_name;
        bool any = false;
        for (const Object& object : objects) {
            const Properties* adapter = object.interface(adapter_iface);
            if (adapter == nullptr) {
                continue;
            }
            any = true;
            if (!wanted.empty() ? object.path == wanted : adapter->flag("Powered")) {
                if (!adapter->flag("Powered")) {
                    throw TransportError("Bluetooth adapter " + adapter_name + " is powered off.");
                }
                return object.path;
            }
        }
        if (!wanted.empty()) {
            throw TransportError("Bluetooth adapter " + adapter_name + " does not exist.");
        }
        throw TransportError(any ? "Every Bluetooth adapter is powered off."
                                 : "BlueZ reports no Bluetooth adapter.");
    }

    /// Discovery restricted to the SynoRing service UUID, for as long as the
    /// object lives.
    class Discovery {
    public:
        Discovery(Impl& impl, std::string adapter, std::uint64_t cancel)
            : impl_(impl), adapter_(std::move(adapter)) {
            const Build filter = [](sd_bus_message* m) {
                check(sd_bus_message_open_container(m, 'a', "{sv}"), "open filter");
                check(sd_bus_message_open_container(m, 'e', "sv"), "open entry");
                check(sd_bus_message_append_basic(m, 's', "UUIDs"), "append key");
                check(sd_bus_message_open_container(m, 'v', "as"), "open variant");
                check(sd_bus_message_open_container(m, 'a', "s"), "open array");
                check(sd_bus_message_append_basic(m, 's', service_uuid), "append uuid");
                check(sd_bus_message_close_container(m), "close array");
                check(sd_bus_message_close_container(m), "close variant");
                check(sd_bus_message_close_container(m), "close entry");
                check(sd_bus_message_open_container(m, 'e', "sv"), "open entry");
                check(sd_bus_message_append_basic(m, 's', "Transport"), "append key");
                check(sd_bus_message_open_container(m, 'v', "s"), "open variant");
                check(sd_bus_message_append_basic(m, 's', "le"), "append transport");
                check(sd_bus_message_close_container(m), "close variant");
                check(sd_bus_message_close_container(m), "close entry");
                check(sd_bus_message_close_container(m), "close filter");
            };
            Reply reply = impl_.invoke("Setting the discovery filter", adapter_, adapter_iface,
                                       "SetDiscoveryFilter", filter, {}, housekeeping_timeout,
                                       &cancel);
            if (!reply.ok) {
                impl_.raise("Setting the discovery filter", reply);
            }
            reply = impl_.invoke("Starting discovery", adapter_, adapter_iface, "StartDiscovery",
                                 {}, {}, housekeeping_timeout, &cancel);
            // InProgress: this connection is discovering already.
            if (!reply.ok && !reply.is("org.bluez.Error.InProgress")) {
                impl_.raise("Starting discovery", reply);
            }
        }
        Discovery(const Discovery&) = delete;
        Discovery& operator=(const Discovery&) = delete;
        ~Discovery() {
            try {
                impl_.invoke("Stopping discovery", adapter_, adapter_iface, "StopDiscovery", {}, {},
                             housekeeping_timeout, nullptr);
            } catch (const std::exception& e) {
                detail::log(LogLevel::Debug, std::string("BlueZ backend: ") + e.what());
            } catch (...) {
            }
        }

    private:
        Impl& impl_;
        const std::string adapter_;
    };

    // --- Transport operations ------------------------------------------------

    std::vector<Advertisement> scan(milliseconds timeout, const ScanFilter& stop_when) {
        ensure_bus();
        const std::uint64_t cancel = epoch();
        const auto deadline = steady_clock::now() + timeout;
        Objects objects = managed_objects(cancel);
        const std::string adapter = select_adapter(objects);
        const Discovery discovery(*this, adapter, cancel);

        std::vector<Advertisement> found;
        for (;;) {
            for (const Object& object : objects) {
                const Properties* device = object.interface(device_iface);
                if (device == nullptr || !is_ring(*device, adapter)) {
                    continue;
                }
                // BlueZ keeps devices it saw earlier. RSSI is present only for
                // devices heard during a discovery that is running now; a ring
                // this host is still connected to does not advertise.
                const std::optional<std::int64_t> rssi = device->integer("RSSI");
                if (!rssi && !device->flag("Connected")) {
                    continue;
                }
                Advertisement advertisement;
                advertisement.address = device->string("Address");
                advertisement.name = device->string("Name");
                if (advertisement.name.empty()) {
                    advertisement.name = device->string("Alias");
                }
                if (rssi) {
                    advertisement.rssi_dbm = static_cast<int>(*rssi);
                    std::lock_guard<std::mutex> lock(info_mutex);
                    last_rssi[lower(advertisement.address)] = static_cast<int>(*rssi);
                }
                const auto known = std::find_if(
                    found.begin(), found.end(), [&](const Advertisement& other) {
                        return lower(other.address) == lower(advertisement.address);
                    });
                if (known != found.end()) {
                    *known = advertisement;  // Fresher signal strength.
                    continue;
                }
                found.push_back(advertisement);
                if (stop_when && stop_when(advertisement)) {
                    return found;
                }
            }
            const auto now = steady_clock::now();
            if (now >= deadline) {
                return found;
            }
            pause(std::min(scan_poll_interval,
                           std::chrono::duration_cast<milliseconds>(deadline - now) +
                               milliseconds(1)),
                  cancel, "scanning");
            objects = managed_objects(cancel);
        }
    }

    static std::string find_device(const Objects& objects, const std::string& adapter,
                                   const std::string& address) {
        const std::string wanted = lower(address);
        for (const Object& object : objects) {
            const Properties* device = object.interface(device_iface);
            if (device != nullptr && device->string("Adapter") == adapter &&
                lower(device->string("Address")) == wanted) {
                return object.path;
            }
        }
        return {};
    }

    static milliseconds remaining(steady_clock::time_point deadline) {
        const auto left =
            std::chrono::duration_cast<milliseconds>(deadline - steady_clock::now());
        return std::max(left, milliseconds(1));
    }

    void connect(const std::string& address, milliseconds timeout) {
        ensure_bus();
        release_link(true);  // A previous link, if the caller never disconnected.
        const std::uint64_t cancel = epoch();
        const auto deadline = steady_clock::now() + timeout;

        Objects objects = managed_objects(cancel);
        const std::string adapter = select_adapter(objects);
        std::string path = find_device(objects, adapter, address);
        if (path.empty()) {
            // BlueZ only has objects for devices it has seen: look for it.
            const Discovery discovery(*this, adapter, cancel);
            while (path.empty()) {
                if (steady_clock::now() >= deadline) {
                    throw NotFound("No SynoRing with address " + address + " was found.");
                }
                pause(scan_poll_interval, cancel, "looking for the ring");
                objects = managed_objects(cancel);
                path = find_device(objects, adapter, address);
            }
        }

        {
            std::lock_guard<std::mutex> lock(bus_mutex);
            if (bus == nullptr || bus_failed) {
                throw TransportError("The connection to the D-Bus system bus was lost.");
            }
            const std::string match =
                "type='signal',sender='org.bluez',"
                "interface='org.freedesktop.DBus.Properties',member='PropertiesChanged',"
                "path_namespace='" + path + "'";
            check(sd_bus_add_match(bus, &properties_slot, match.c_str(),
                                   &Impl::on_properties_changed, this),
                  "add_match");
            device_path = path;
        }
        {
            std::lock_guard<std::mutex> lock(info_mutex);
            info = LinkInfo{};
            info.address = address;
            const auto rssi = last_rssi.find(lower(address));
            if (rssi != last_rssi.end()) {
                info.rssi_dbm = rssi->second;
            }
        }

        try {
            const Object* object = find_object(objects, path);
            const Properties* device = object != nullptr ? object->interface(device_iface) : nullptr;
            if (device == nullptr || !device->flag("Connected")) {
                const Reply reply = invoke("Connecting to " + address, path, device_iface, "Connect",
                                           {}, {}, remaining(deadline), &cancel);
                if (!reply.ok) {
                    if (reply.is("org.freedesktop.DBus.Error.UnknownObject")) {
                        throw NotFound("No SynoRing with address " + address + " was found.");
                    }
                    throw TransportError("Connecting to " + address + " failed: " + reply.text());
                }
            }

            // Connect returns once the link is up; GATT discovery follows.
            for (;;) {
                objects = managed_objects(cancel);
                object = find_object(objects, path);
                device = object != nullptr ? object->interface(device_iface) : nullptr;
                if (device == nullptr || !device->flag("Connected")) {
                    throw TransportError("The ring at " + address +
                                         " disconnected during service discovery.");
                }
                if (device->flag("ServicesResolved")) {
                    break;
                }
                if (steady_clock::now() >= deadline) {
                    throw Timeout("GATT services of " + address + " were not resolved in time.");
                }
                pause(resolve_poll_interval, cancel, "discovering services");
            }

            std::map<std::string, Channel> by_path;
            std::map<Channel, std::string> by_channel;
            std::optional<unsigned> mtu;
            const std::string prefix = path + "/";
            for (const Object& candidate : objects) {
                const Properties* characteristic = candidate.interface(characteristic_iface);
                if (characteristic == nullptr || !starts_with(candidate.path, prefix)) {
                    continue;
                }
                const std::string uuid = lower(characteristic->string("UUID"));
                for (const Channel channel : all_channels) {
                    if (uuid == characteristic_uuid(channel)) {
                        by_path[candidate.path] = channel;
                        by_channel[channel] = candidate.path;
                        if (const auto value = characteristic->integer("MTU")) {
                            mtu = static_cast<unsigned>(*value);  // BlueZ 5.62 and later.
                        }
                    }
                }
            }
            for (const Channel channel :
                 {Channel::Info, Channel::Status, Channel::Command, Channel::Event}) {
                if (by_channel.count(channel) == 0) {
                    throw TransportError("The device at " + address +
                                         " does not expose the SynoRing " + to_string(channel) +
                                         " characteristic.");
                }
            }

            std::lock_guard<std::mutex> lock(bus_mutex);
            if (device_path != path) {
                // disconnect() ran after the last wait above.
                throw Disconnected("Disconnected while connecting to " + address + ".");
            }
            channel_by_path = std::move(by_path);
            path_by_channel = std::move(by_channel);
            subscribed.clear();
            link_up = true;
            std::lock_guard<std::mutex> info_lock(info_mutex);
            info.connected = true;
            info.mtu = mtu;
        } catch (...) {
            release_link(true);
            throw;
        }
    }

    /// Forget the current link and, with `hang_up`, ask BlueZ to drop it (which
    /// also cancels a connection attempt in progress). Never throws.
    void release_link(bool hang_up) noexcept {
        std::string path;
        {
            std::lock_guard<std::mutex> lock(bus_mutex);
            path.swap(device_path);
            // Without the match no further packet or loss report can follow.
            properties_slot = sd_bus_slot_unref(properties_slot);
            link_up = false;
            channel_by_path.clear();
            path_by_channel.clear();
            subscribed.clear();
        }
        {
            std::lock_guard<std::mutex> lock(info_mutex);
            info.connected = false;
        }
        if (path.empty() || !hang_up) {
            return;
        }
        try {
            // BlueZ answers once the link is really down, about two seconds
            // after the request for a connected device.
            invoke("Disconnecting", path, device_iface, "Disconnect", {}, {},
                   housekeeping_timeout, nullptr);
        } catch (const std::exception& e) {
            detail::log(LogLevel::Debug, std::string("BlueZ backend: ") + e.what());
        } catch (...) {
        }
    }

    void disconnect() noexcept {
        {
            std::lock_guard<std::mutex> lock(wait_mutex);
            ++cancel_epoch;  // Unblocks scan/connect/read/write/subscribe.
        }
        wait_cv.notify_all();
        release_link(true);
    }

    /// Path of a channel's characteristic on the current link.
    std::string characteristic(Channel channel) {
        std::lock_guard<std::mutex> lock(bus_mutex);
        if (!link_up) {
            throw Disconnected("Not connected.");
        }
        const auto it = path_by_channel.find(channel);
        if (it == path_by_channel.end()) {
            throw TransportError(std::string("The ring does not expose the ") +
                                 to_string(channel) + " characteristic.");
        }
        return it->second;
    }

    Bytes read(Channel channel, milliseconds timeout) {
        const std::uint64_t cancel = epoch();
        const std::string path = characteristic(channel);
        const std::string what = std::string("Reading ") + to_string(channel);
        Bytes value;
        const Build build = [](sd_bus_message* m) {
            check(sd_bus_message_append(m, "a{sv}", 0), "append options");
        };
        const Parse parse = [&value](sd_bus_message* m) {
            const void* data = nullptr;
            std::size_t size = 0;
            check(sd_bus_message_read_array(m, 'y', &data, &size), "read value");
            const auto* bytes = static_cast<const std::uint8_t*>(data);
            value = size > 0 ? Bytes(bytes, bytes + size) : Bytes();
        };
        const Reply reply =
            invoke(what, path, characteristic_iface, "ReadValue", build, parse, timeout, &cancel);
        if (!reply.ok) {
            raise(what, reply);
        }
        return value;
    }

    void write(Channel channel, const Bytes& data, milliseconds timeout) {
        const std::uint64_t cancel = epoch();
        const std::string path = characteristic(channel);
        const std::string what = std::string("Writing ") + to_string(channel);
        const Build build = [&data](sd_bus_message* m) {
            check(sd_bus_message_append_array(m, 'y', data.data(), data.size()), "append value");
            // "request" = Write Request, i.e. write with response.
            check(sd_bus_message_open_container(m, 'a', "{sv}"), "open options");
            check(sd_bus_message_open_container(m, 'e', "sv"), "open entry");
            check(sd_bus_message_append_basic(m, 's', "type"), "append key");
            check(sd_bus_message_open_container(m, 'v', "s"), "open variant");
            check(sd_bus_message_append_basic(m, 's', "request"), "append type");
            check(sd_bus_message_close_container(m), "close variant");
            check(sd_bus_message_close_container(m), "close entry");
            check(sd_bus_message_close_container(m), "close options");
        };
        const Reply reply =
            invoke(what, path, characteristic_iface, "WriteValue", build, {}, timeout, &cancel);
        if (!reply.ok) {
            raise(what, reply);
        }
    }

    void subscribe(Channel channel) {
        const std::uint64_t cancel = epoch();
        const std::string path = characteristic(channel);
        {
            std::lock_guard<std::mutex> lock(bus_mutex);
            // Registered first, so that no notification can slip past between
            // BlueZ enabling them and this call returning.
            if (!subscribed.insert(channel).second) {
                return;
            }
        }
        const std::string what = std::string("Subscribing to ") + to_string(channel);
        try {
            const Reply reply = invoke(what, path, characteristic_iface, "StartNotify", {}, {},
                                       notify_timeout, &cancel);
            // BlueZ refuses a second StartNotify from the same client.
            const bool already =
                reply.is("org.bluez.Error.InProgress") ||
                reply.error_message.find("Already notifying") != std::string::npos;
            if (!reply.ok && !already) {
                raise(what, reply);
            }
        } catch (...) {
            std::lock_guard<std::mutex> lock(bus_mutex);
            subscribed.erase(channel);
            throw;
        }
    }

    void unsubscribe(Channel channel) noexcept {
        std::string path;
        {
            std::lock_guard<std::mutex> lock(bus_mutex);
            if (subscribed.erase(channel) == 0 || !link_up) {
                return;
            }
            const auto it = path_by_channel.find(channel);
            if (it == path_by_channel.end()) {
                return;
            }
            path = it->second;
        }
        try {
            invoke(std::string("Unsubscribing from ") + to_string(channel), path,
                   characteristic_iface, "StopNotify", {}, {}, housekeeping_timeout, nullptr);
        } catch (const std::exception& e) {
            detail::log(LogLevel::Debug, std::string("BlueZ backend: ") + e.what());
        } catch (...) {
        }
    }

    LinkInfo link_info() const {
        std::lock_guard<std::mutex> lock(info_mutex);
        return info;
    }
};

// --- public surface ---------------------------------------------------------------

BluezTransport::BluezTransport(std::string adapter)
    : impl_(std::make_unique<Impl>(*this, std::move(adapter))) {}

BluezTransport::~BluezTransport() {
    impl_->disconnect();
    impl_->close_bus();
}

std::vector<Advertisement> BluezTransport::scan(std::chrono::milliseconds timeout,
                                                const ScanFilter& stop_when) {
    return impl_->scan(timeout, stop_when);
}

void BluezTransport::connect(const std::string& address, std::chrono::milliseconds timeout) {
    impl_->connect(address, timeout);
}

void BluezTransport::disconnect() { impl_->disconnect(); }

Bytes BluezTransport::read(Channel channel, std::chrono::milliseconds timeout) {
    return impl_->read(channel, timeout);
}

void BluezTransport::write(Channel channel, const Bytes& data, std::chrono::milliseconds timeout) {
    impl_->write(channel, data, timeout);
}

void BluezTransport::subscribe(Channel channel) { impl_->subscribe(channel); }

void BluezTransport::unsubscribe(Channel channel) { impl_->unsubscribe(channel); }

LinkInfo BluezTransport::link_info() const { return impl_->link_info(); }

}  // namespace bluez
}  // namespace synosdk
