#pragma once

#include <array>
#include <blake3.h>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace ether::store {

// Content hash of a chunk: BLAKE3-256 over the plaintext bytes.
using chunk_hash = std::array<std::byte, 32>;

std::span<const std::byte> as_bytes(std::string_view text);
std::string to_hex(std::span<const std::byte> data);
// Throws std::runtime_error on odd length or non-hex input.
chunk_hash from_hex(std::string_view hex);

class hasher {
  public:
    hasher() { blake3_hasher_init(&ctx_); }
    void update(std::span<const std::byte> data) {
        blake3_hasher_update(&ctx_, data.data(), data.size());
    }
    chunk_hash finish() {
        chunk_hash out{};
        blake3_hasher_finalize(&ctx_, reinterpret_cast<std::uint8_t*>(out.data()), out.size());
        return out;
    }

  private:
    blake3_hasher ctx_;
};

chunk_hash hash_bytes(std::span<const std::byte> data);
std::string hash_hex(std::span<const std::byte> data);

} // namespace ether::store
