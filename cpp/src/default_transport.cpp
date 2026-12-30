// SPDX-License-Identifier: Apache-2.0
#include "synosdk/transport.hpp"

#if defined(SYNOSDK_HAVE_BLUEZ)
#include "bluez/bluez_transport.hpp"
#endif

namespace synosdk {

bool has_default_transport() noexcept {
#if defined(SYNOSDK_HAVE_BLUEZ)
    return true;
#else
    return false;
#endif
}

std::shared_ptr<Transport> make_default_transport() {
#if defined(SYNOSDK_HAVE_BLUEZ)
    return std::make_shared<bluez::BluezTransport>();
#else
    throw Unsupported(
        "This build of synosdk has no built-in BLE backend (the BlueZ backend is Linux-only "
        "and is enabled with -DSYNOSDK_BLUEZ=ON). Pass your own synosdk::Transport in "
        "ConnectOptions::transport.");
#endif
}

}  // namespace synosdk
