// SPDX-License-Identifier: Apache-2.0
//
// synosdk_dump: decode raw notification payloads into one JSON object per
// line, for checking the SDK implementations against each other.
//
//   synosdk_dump --accel-fs 4 --gyro-fs 2000 < frames.txt
//
// Input, one payload per line:
//   imu   <hex of one ImuBatch notification>
//   touch <hex of one TouchFrame notification>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>

#include "dump_format.hpp"

namespace {

void usage(std::ostream& os) {
    os << "usage: synosdk_dump [--accel-fs 2|4|8|16] [--gyro-fs 250|500|1000|2000]\n"
          "\n"
          "Reads lines '<channel> <hex>' from stdin, where channel is 'imu' or 'touch'\n"
          "and hex is one raw notification payload, and prints one JSON object per\n"
          "IMU sample or touch frame. Blank lines and lines starting with '#' are\n"
          "skipped. Defaults: --accel-fs 4 --gyro-fs 2000.\n"
          "\n"
          "Exit status: 0 if every line decoded, 1 if any line was rejected (reported\n"
          "on stderr; the remaining lines are still processed), 2 on a usage error.\n";
}

bool parse_u32(const char* text, std::uint32_t& out) {
    char* end = nullptr;
    const unsigned long value = std::strtoul(text, &end, 10);
    if (end == text || *end != '\0' || value > 0xfffffffful) {
        return false;
    }
    out = static_cast<std::uint32_t>(value);
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    synosdk::ImuConfig config;
    config.accel_fs_g = 4;
    config.gyro_fs_dps = 2000;
    int i = 1;
    while (i < argc) {
        const std::string arg = argv[i];
        if (arg == "-h" || arg == "--help") {
            usage(std::cout);
            return 0;
        }
        std::uint32_t* target = nullptr;
        if (arg == "--accel-fs") {
            target = &config.accel_fs_g;
        } else if (arg == "--gyro-fs") {
            target = &config.gyro_fs_dps;
        }
        if (target == nullptr || i + 1 >= argc || !parse_u32(argv[i + 1], *target)) {
            std::cerr << "synosdk_dump: bad argument '" << arg << "'\n";
            usage(std::cerr);
            return 2;
        }
        i += 2;
    }
    try {
        synosdk::codec::accel_scale_g(config.accel_fs_g);
        synosdk::codec::gyro_scale_dps(config.gyro_fs_dps);
    } catch (const synosdk::Error& e) {
        std::cerr << "synosdk_dump: " << e.what() << "\n";
        return 2;
    }

    std::ios::sync_with_stdio(false);
    bool failed = false;
    std::string line;
    std::string out;
    std::string error;
    unsigned long long number = 0;
    while (std::getline(std::cin, line)) {
        ++number;
        if (synosdk_dump::dump_line(line, config, out, error)) {
            std::cout << out;
        } else {
            std::cerr << "synosdk_dump: line " << number << ": " << error << "\n";
            failed = true;
        }
    }
    std::cout.flush();
    return failed ? 1 : 0;
}
