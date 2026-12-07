#include "ether/content/hash.hpp"

#include <cstdio>
#include <stdexcept>

namespace ether::store {

std::span<const std::byte> as_bytes(std::string_view text) {
    return {reinterpret_cast<const std::byte*>(text.data()), text.size()};
}

std::string to_hex(std::span<const std::byte> data) {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string out;
    out.resize(data.size() * 2);
    for (std::size_t i = 0; i < data.size(); ++i) {
        const auto value = static_cast<unsigned char>(data[i]);
        out[i * 2] = kDigits[value >> 4];
        out[i * 2 + 1] = kDigits[value & 0x0F];
    }
    return out;
}

chunk_hash from_hex(std::string_view hex) {
    if (hex.size() != 64) {
        throw std::runtime_error{"hex string must be 64 characters"};
    }
    auto nibble = [](char c) -> unsigned {
        if (c >= '0' && c <= '9') {
            return static_cast<unsigned>(c - '0');
        }
        if (c >= 'a' && c <= 'f') {
            return static_cast<unsigned>(c - 'a' + 10);
        }
        if (c >= 'A' && c <= 'F') {
            return static_cast<unsigned>(c - 'A' + 10);
        }
        throw std::runtime_error{"invalid hex character"};
    };
    chunk_hash out{};
    for (std::size_t i = 0; i < out.size(); ++i) {
        const auto hi = nibble(hex[i * 2]);
        const auto lo = nibble(hex[i * 2 + 1]);
        out[i] = static_cast<std::byte>((hi << 4) | lo);
    }
    return out;
}

chunk_hash hash_bytes(std::span<const std::byte> data) {
    hasher h;
    h.update(data);
    return h.finish();
}

std::string hash_hex(std::span<const std::byte> data) {
    return to_hex(hash_bytes(data));
}

} // namespace ether::store
