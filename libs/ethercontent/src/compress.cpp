#include "ether/content/compress.hpp"

#include <cstdint>
#include <stdexcept>

#include <zstd.h>

namespace ether::store {

std::vector<std::byte> zstd_compress(std::span<const std::byte> data, int level) {
    std::vector<std::byte> out(ZSTD_compressBound(data.size()));
    const std::size_t written =
        ZSTD_compress(out.data(), out.size(), data.data(), data.size(), level);
    if (ZSTD_isError(written) != 0U) {
        throw std::runtime_error{std::string{"zstd compress failed: "} +
                                 ZSTD_getErrorName(written)};
    }
    out.resize(written);
    return out;
}

std::vector<std::byte> zstd_decompress(std::span<const std::byte> data,
                                       std::size_t expected_plain_size) {
    std::vector<std::byte> out(expected_plain_size);
    const std::size_t written = ZSTD_decompress(out.data(), out.size(), data.data(), data.size());
    if (ZSTD_isError(written) != 0U) {
        throw std::runtime_error{std::string{"zstd decompress failed: "} +
                                 ZSTD_getErrorName(written)};
    }
    if (written != expected_plain_size) {
        throw std::runtime_error{"zstd decompress size mismatch"};
    }
    out.resize(written);
    return out;
}

std::uint64_t zstd_plain_size(std::span<const std::byte> data) {
    const unsigned long long size = ZSTD_getFrameContentSize(data.data(), data.size());
    if (size == ZSTD_CONTENTSIZE_ERROR || size == ZSTD_CONTENTSIZE_UNKNOWN) {
        throw std::runtime_error{"zstd frame does not record its content size"};
    }
    return static_cast<std::uint64_t>(size);
}

} // namespace ether::store
