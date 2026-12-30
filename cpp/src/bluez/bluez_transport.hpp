// SPDX-License-Identifier: Apache-2.0
//
// Linux BLE backend: BlueZ over D-Bus, spoken with sd-bus (libsystemd).
//
// Internal header; applications get this backend from
// synosdk::make_default_transport() or by leaving ConnectOptions::transport
// empty. Built only with -DSYNOSDK_BLUEZ=ON (Linux).
#pragma once

#include <chrono>
#include <memory>
#include <string>
#include <vector>

#include "synosdk/transport.hpp"

namespace synosdk {
namespace bluez {

class BluezTransport final : public Transport {
public:
    /// `adapter` is a BlueZ adapter name such as "hci0"; empty selects the
    /// first powered adapter.
    explicit BluezTransport(std::string adapter = {});
    ~BluezTransport() override;

    std::vector<Advertisement> scan(std::chrono::milliseconds timeout,
                                    const ScanFilter& stop_when = {}) override;
    void connect(const std::string& address, std::chrono::milliseconds timeout) override;
    void disconnect() override;
    Bytes read(Channel channel, std::chrono::milliseconds timeout) override;
    void write(Channel channel, const Bytes& data, std::chrono::milliseconds timeout) override;
    void subscribe(Channel channel) override;
    void unsubscribe(Channel channel) override;
    LinkInfo link_info() const override;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace bluez
}  // namespace synosdk
