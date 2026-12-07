#include "ether/content/chunker.hpp"

#include <array>

namespace ether::store {
namespace {

// Gear table from splitmix64 with a fixed seed: deterministic across builds
// and platforms, which keeps cut points identical everywhere.
const std::array<std::uint64_t, 256>& gear_table() {
    static const std::array<std::uint64_t, 256> table = [] {
        std::array<std::uint64_t, 256> out{};
        for (std::size_t i = 0; i < out.size(); ++i) {
            std::uint64_t z = static_cast<std::uint64_t>(i) + 0x9E3779B97F4A7C15ull;
            z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
            z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
            out[i] = z ^ (z >> 31);
        }
        return out;
    }();
    return table;
}

std::uint64_t mask_for(std::size_t span) {
    std::size_t bits = 1;
    while ((std::size_t{1} << (bits + 1)) <= span && bits < 32) {
        ++bits;
    }
    return (std::uint64_t{1} << bits) - 1;
}

} // namespace

chunker::chunker(chunking_params params) : params_(params) {
    mask_s_ = mask_for(params_.avg_size - params_.min_size);
    mask_l_ = mask_s_ >> 1;
}

std::vector<std::vector<std::byte>> chunker::consume(std::span<const std::byte> data) {
    buf_.insert(buf_.end(), data.begin(), data.end());
    return drain(false);
}

std::vector<std::vector<std::byte>> chunker::flush() {
    return drain(true);
}

void chunker::reset() {
    buf_.clear();
    chunk_start_ = 0;
    scanned_ = 0;
    hash_ = 0;
}

std::vector<std::vector<std::byte>> chunker::drain(bool final) {
    std::vector<std::vector<std::byte>> out;
    const auto& gear = gear_table();

    std::size_t i = scanned_;
    while (i < buf_.size()) {
        hash_ = (hash_ << 1) + gear[static_cast<unsigned char>(buf_[i])];
        ++i;
        const std::size_t size = i - chunk_start_;
        if (size < params_.min_size) {
            continue;
        }
        bool cut = size >= params_.max_size;
        if (!cut) {
            const std::uint64_t mask = (size <= params_.avg_size) ? mask_s_ : mask_l_;
            cut = (hash_ & mask) == 0;
        }
        if (cut) {
            out.emplace_back(buf_.begin() + static_cast<std::ptrdiff_t>(chunk_start_),
                             buf_.begin() + static_cast<std::ptrdiff_t>(i));
            chunk_start_ = i;
            hash_ = 0;
        }
    }
    scanned_ = i;

    if (final && chunk_start_ < buf_.size()) {
        out.emplace_back(buf_.begin() + static_cast<std::ptrdiff_t>(chunk_start_), buf_.end());
        chunk_start_ = buf_.size();
    }

    if (chunk_start_ > 0) {
        buf_.erase(buf_.begin(), buf_.begin() + static_cast<std::ptrdiff_t>(chunk_start_));
        scanned_ -= chunk_start_;
        chunk_start_ = 0;
    }
    return out;
}

} // namespace ether::store
