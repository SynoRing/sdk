// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <functional>
#include <string>

#include "synosdk/types.hpp"

namespace synosdk {

/// Receives the SDK's own diagnostics (reconnect attempts, dropped payloads,
/// degraded modes). Called from SDK threads; must not call back into the SDK.
using LogHandler = std::function<void(LogLevel level, const std::string& message)>;

/// Replace the process-wide log handler. The default writes warnings and
/// errors to stderr; pass an empty handler to silence the SDK.
void set_log_handler(LogHandler handler);

}  // namespace synosdk
