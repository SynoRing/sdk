// SPDX-License-Identifier: Apache-2.0
#include <cstdio>
#include <cstdlib>

#include "harness.hpp"
#include "synosdk/logging.hpp"

int main(int argc, char** argv) {
    // The tests provoke reconnects, timeouts and malformed payloads on
    // purpose; keep the SDK's warnings out of the output unless asked for.
    if (std::getenv("SYNOSDK_TEST_LOG") != nullptr) {
        synosdk::set_log_handler([](synosdk::LogLevel level, const std::string& message) {
            std::fprintf(stderr, "    [sdk %u] %s\n", static_cast<unsigned>(level),
                         message.c_str());
        });
    } else {
        synosdk::set_log_handler({});
    }
    return harness::run(argc, argv);
}
