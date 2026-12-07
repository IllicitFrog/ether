#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace ether::store {

// Throws std::runtime_error on failure or size mismatch.
std::vector<std::byte> zstd_compress(std::span<const std::byte> data, int level);
std::vector<std::byte> zstd_decompress(std::span<const std::byte> data,
                                       std::size_t expected_plain_size);

// Decompressed size recorded in the zstd frame header; throws when unknown.
std::uint64_t zstd_plain_size(std::span<const std::byte> data);

} // namespace ether::store
