// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <string>

#include "synosdk/logging.hpp"

namespace synosdk {
namespace detail {

/// Emit one SDK diagnostic through the installed handler.
void log(LogLevel level, const std::string& message);

}  // namespace detail
}  // namespace synosdk
