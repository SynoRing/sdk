// SPDX-License-Identifier: Apache-2.0
//
// Line format of synosdk_dump, shared by the tool and its tests. The other
// SDK implementations print the same bytes for the same input, so nothing
// here may change without changing them too.
#pragma once

#include <cinttypes>
#include <cstdio>
#include <string>

#include "synosdk/codec.hpp"
#include "synosdk/types.hpp"

namespace synosdk_dump {

inline void append_float(std::string& out, double value) {
    char text[64];
    std::snprintf(text, sizeof(text), "%.6f", value);
    out += text;
}

inline void append_u64(std::string& out, std::uint64_t value) {
    char text[32];
    std::snprintf(text, sizeof(text), "%" PRIu64, value);
    out += text;
}

/// One line per sample:
/// {"ch":"imu","seq":N,"i":k,"t_dev_us":T,"a":[x,y,z],"g":[x,y,z],"q":[w,x,y,z],"qvar_mv":V}
/// with "q":null when the batch carries no orientation. "qvar_mv" is the Qvar
/// count over 78, 0 when the sample carries none.
inline std::string format_imu(const synosdk::ImuBatch& batch) {
    std::string out;
    for (std::size_t i = 0; i < batch.samples.size(); ++i) {
        const synosdk::ImuSample& s = batch.samples[i];
        out += "{\"ch\":\"imu\",\"seq\":";
        append_u64(out, batch.seq);
        out += ",\"i\":";
        append_u64(out, i);
        out += ",\"t_dev_us\":";
        append_u64(out, s.t_dev_us);
        out += ",\"a\":[";
        append_float(out, s.accel_g.x);
        out += ',';
        append_float(out, s.accel_g.y);
        out += ',';
        append_float(out, s.accel_g.z);
        out += "],\"g\":[";
        append_float(out, s.gyro_dps.x);
        out += ',';
        append_float(out, s.gyro_dps.y);
        out += ',';
        append_float(out, s.gyro_dps.z);
        out += "],\"q\":";
        if (s.orientation) {
            out += '[';
            append_float(out, s.orientation->w);
            out += ',';
            append_float(out, s.orientation->x);
            out += ',';
            append_float(out, s.orientation->y);
            out += ',';
            append_float(out, s.orientation->z);
            out += ']';
        } else {
            out += "null";
        }
        out += ",\"qvar_mv\":";
        append_float(out, s.qvar_mv.value_or(0.0));
        out += "}\n";
    }
    return out;
}

/// {"ch":"touch","t_dev_us":T,"active":bool,"position":p|null,"sensors":[...]}
inline std::string format_touch(const synosdk::TouchFrame& frame) {
    std::string out = "{\"ch\":\"touch\",\"t_dev_us\":";
    append_u64(out, frame.t_dev_us);
    out += ",\"active\":";
    out += frame.active ? "true" : "false";
    out += ",\"position\":";
    if (frame.position) {
        append_float(out, *frame.position);
    } else {
        out += "null";
    }
    out += ",\"sensors\":[";
    for (std::size_t i = 0; i < frame.sensors.size(); ++i) {
        if (i != 0) {
            out += ',';
        }
        out += std::to_string(frame.sensors[i]);
    }
    out += "]}\n";
    return out;
}

/// Decode a string of hex digits. Returns false on an odd length or a
/// character that is not a hex digit.
inline bool parse_hex(const std::string& hex, synosdk::Bytes& out) {
    const auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    if (hex.size() % 2 != 0) {
        return false;
    }
    out.clear();
    out.reserve(hex.size() / 2);
    for (std::size_t i = 0; i < hex.size(); i += 2) {
        const int hi = nibble(hex[i]);
        const int lo = nibble(hex[i + 1]);
        if (hi < 0 || lo < 0) {
            return false;
        }
        out.push_back(static_cast<std::uint8_t>((hi << 4) | lo));
    }
    return true;
}

/// Process one input line "<channel> <hex>". Blank lines and lines starting
/// with '#' produce nothing. Returns false and sets `error` when the line is
/// malformed or the payload does not decode.
inline bool dump_line(const std::string& line, const synosdk::ImuConfig& config,
                      std::string& out, std::string& error) {
    out.clear();
    std::size_t begin = line.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos || line[begin] == '#') {
        return true;
    }
    std::size_t end = line.find_last_not_of(" \t\r\n");
    const std::string body = line.substr(begin, end - begin + 1);
    const std::size_t space = body.find_first_of(" \t");
    const std::string channel = body.substr(0, space);
    std::string hex;
    if (space != std::string::npos) {
        const std::size_t hex_begin = body.find_first_not_of(" \t", space);
        if (hex_begin != std::string::npos) {
            hex = body.substr(hex_begin);
        }
    }
    synosdk::Bytes payload;
    if (!parse_hex(hex, payload)) {
        error = "payload is not an even number of hex digits";
        return false;
    }
    try {
        if (channel == "imu") {
            out = format_imu(synosdk::codec::decode_imu(payload, config, true));
        } else if (channel == "touch") {
            out = format_touch(synosdk::codec::decode_touch(payload));
        } else {
            error = "unknown channel '" + channel + "' (expected imu or touch)";
            return false;
        }
    } catch (const synosdk::Error& e) {
        error = e.what();
        return false;
    }
    return true;
}

}  // namespace synosdk_dump
