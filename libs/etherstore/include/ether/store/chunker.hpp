#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace ether::store {

// FastCDC content-defined chunking. Cut points depend only on content, so
// identical data always produces identical chunks and small edits shift only
// nearby boundaries.
struct chunking_params {
    std::size_t min_size;
    std::size_t avg_size;
    std::size_t max_size;
};

class chunker {
  public:
    explicit chunker(chunking_params params);

    // Append data; returns chunks completed by this append.
    std::vector<std::vector<std::byte>> consume(std::span<const std::byte> data);

    // Returns the final (possibly short) chunk. Call once at end of input.
    std::vector<std::vector<std::byte>> flush();

    void reset();

  private:
    std::vector<std::vector<std::byte>> drain(bool final);

    chunking_params params_;
    std::uint64_t mask_s_;
    std::uint64_t mask_l_;
    std::vector<std::byte> buf_;
    std::size_t chunk_start_{0};
    std::size_t scanned_{0};
    std::uint64_t hash_{0};
};

} // namespace ether::store
