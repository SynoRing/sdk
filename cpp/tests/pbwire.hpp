// SPDX-License-Identifier: Apache-2.0
//
// A minimal protobuf wire-format writer and reader for the tests. It shares
// no code with nanopb or the generated sources, so payloads built here are an
// independent check of the SDK's codec.
#pragma once

#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

namespace pbwire {

using Bytes = std::vector<std::uint8_t>;

inline void put_varint(Bytes& out, std::uint64_t value) {
    while (value >= 0x80) {
        out.push_back(static_cast<std::uint8_t>(value | 0x80));
        value >>= 7;
    }
    out.push_back(static_cast<std::uint8_t>(value));
}

inline std::uint64_t zigzag(std::int64_t value) {
    return (static_cast<std::uint64_t>(value) << 1) ^ static_cast<std::uint64_t>(value >> 63);
}

inline std::int64_t unzigzag(std::uint64_t value) {
    return static_cast<std::int64_t>(value >> 1) ^ -static_cast<std::int64_t>(value & 1);
}

class Writer {
public:
    /// uint32 / uint64 / bool / enum field.
    Writer& varint(std::uint32_t field, std::uint64_t value) {
        put_varint(bytes_, (static_cast<std::uint64_t>(field) << 3) | 0);
        put_varint(bytes_, value);
        return *this;
    }
    /// sint32 / sint64 field.
    Writer& sint(std::uint32_t field, std::int64_t value) { return varint(field, zigzag(value)); }
    /// double field.
    Writer& f64(std::uint32_t field, double value) {
        put_varint(bytes_, (static_cast<std::uint64_t>(field) << 3) | 1);
        std::uint64_t raw;
        std::memcpy(&raw, &value, sizeof(raw));
        for (int i = 0; i < 8; ++i) {
            bytes_.push_back(static_cast<std::uint8_t>(raw >> (8 * i)));
        }
        return *this;
    }
    /// bytes field.
    Writer& bytes(std::uint32_t field, const Bytes& value) {
        put_varint(bytes_, (static_cast<std::uint64_t>(field) << 3) | 2);
        put_varint(bytes_, value.size());
        bytes_.insert(bytes_.end(), value.begin(), value.end());
        return *this;
    }
    /// string field.
    Writer& str(std::uint32_t field, const std::string& value) {
        return bytes(field, Bytes(value.begin(), value.end()));
    }
    /// Embedded message field.
    Writer& msg(std::uint32_t field, const Writer& value) { return bytes(field, value.bytes_); }
    /// Packed repeated uint32 / enum field.
    Writer& packed(std::uint32_t field, const std::vector<std::uint64_t>& values) {
        Bytes body;
        for (std::uint64_t v : values) {
            put_varint(body, v);
        }
        return bytes(field, body);
    }
    /// Packed repeated sint32 field.
    Writer& packed_sint(std::uint32_t field, const std::vector<std::int64_t>& values) {
        Bytes body;
        for (std::int64_t v : values) {
            put_varint(body, zigzag(v));
        }
        return bytes(field, body);
    }

    const Bytes& data() const { return bytes_; }
    operator const Bytes&() const { return bytes_; }

private:
    Bytes bytes_;
};

struct Field {
    std::uint32_t number = 0;
    std::uint32_t wire = 0;
    std::uint64_t value = 0;  // varint or fixed
    Bytes body;               // length-delimited
};

/// Parse one message level into its fields, in wire order.
inline std::vector<Field> parse(const Bytes& data) {
    std::vector<Field> fields;
    std::size_t pos = 0;
    const auto varint = [&]() {
        std::uint64_t value = 0;
        int shift = 0;
        for (;;) {
            if (pos >= data.size() || shift > 63) {
                throw std::runtime_error("pbwire: truncated varint");
            }
            const std::uint8_t b = data[pos++];
            value |= static_cast<std::uint64_t>(b & 0x7f) << shift;
            if ((b & 0x80) == 0) {
                return value;
            }
            shift += 7;
        }
    };
    while (pos < data.size()) {
        const std::uint64_t key = varint();
        Field f;
        f.number = static_cast<std::uint32_t>(key >> 3);
        f.wire = static_cast<std::uint32_t>(key & 7);
        if (f.wire == 0) {
            f.value = varint();
        } else if (f.wire == 1 || f.wire == 5) {
            const std::size_t n = f.wire == 1 ? 8 : 4;
            if (pos + n > data.size()) {
                throw std::runtime_error("pbwire: truncated fixed");
            }
            for (std::size_t i = 0; i < n; ++i) {
                f.value |= static_cast<std::uint64_t>(data[pos + i]) << (8 * i);
            }
            pos += n;
        } else if (f.wire == 2) {
            const std::uint64_t n = varint();
            if (pos + n > data.size()) {
                throw std::runtime_error("pbwire: truncated bytes");
            }
            f.body.assign(data.begin() + static_cast<std::ptrdiff_t>(pos),
                          data.begin() + static_cast<std::ptrdiff_t>(pos + n));
            pos += static_cast<std::size_t>(n);
        } else {
            throw std::runtime_error("pbwire: unsupported wire type");
        }
        fields.push_back(std::move(f));
    }
    return fields;
}

/// The last occurrence of `number`, or nullptr.
inline const Field* find(const std::vector<Field>& fields, std::uint32_t number) {
    const Field* found = nullptr;
    for (const Field& f : fields) {
        if (f.number == number) {
            found = &f;
        }
    }
    return found;
}

inline std::string hex(const Bytes& data) {
    static const char digits[] = "0123456789abcdef";
    std::string out;
    for (std::uint8_t b : data) {
        out += digits[b >> 4];
        out += digits[b & 15];
    }
    return out;
}

}  // namespace pbwire
