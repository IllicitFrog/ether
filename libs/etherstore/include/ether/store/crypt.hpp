#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace ether::store {

using master_key = std::array<std::byte, 32>;

// HKDF-SHA256 (RFC 5869), 32 output bytes. Info binds the output to its use.
std::array<std::byte, 32> hkdf_sha256(std::span<const std::byte> ikm, std::string_view salt,
                                      std::span<const std::byte> info);

// Deterministic authenticated encryption for chunk payloads (AES-256-GCM).
// Key and nonce are derived from the master key and the chunk's content hash,
// so equal plaintext seals to equal ciphertext — content-addressed storage
// still deduplicates. Output is ciphertext with the 16-byte tag appended.
class aead {
  public:
    static constexpr std::size_t tag_size = 16;

    explicit aead(master_key key);

    std::vector<std::byte> seal(std::span<const std::byte> plaintext,
                                std::span<const std::byte> context) const;
    // Throws std::runtime_error on tamper or wrong key/context.
    std::vector<std::byte> open(std::span<const std::byte> ciphertext_and_tag,
                                std::span<const std::byte> context) const;

  private:
    master_key key_;
};

} // namespace ether::store
