#include <catch2/catch_test_macros.hpp>
#include <random>
#include <vector>

#include <ether/content/compress.hpp>

namespace {

namespace store = ether::store;

std::vector<std::byte> make_random(std::size_t size, std::uint64_t seed) {
    std::mt19937_64 rng{seed};
    std::vector<std::byte> out;
    out.reserve(size);
    for (std::size_t i = 0; i < size; ++i) {
        out.push_back(static_cast<std::byte>(rng() & 0xFF));
    }
    return out;
}

} // namespace

TEST_CASE("round-trips various payload shapes") {
    const std::vector<std::vector<std::byte>> cases = {
        {},
        make_random(1, 1),
        make_random(1000, 2),
        std::vector<std::byte>(4096, std::byte{'a'}), // highly compressible
        make_random(256 * 1024, 3),
    };
    for (const auto& data : cases) {
        const auto compressed = store::zstd_compress(data, 3);
        const auto plain = store::zstd_decompress(compressed, data.size());
        CHECK(plain == data);
    }
}

TEST_CASE("compressible input shrinks") {
    const std::vector<std::byte> data(64 * 1024, std::byte{'x'});
    CHECK(store::zstd_compress(data, 3).size() < data.size() / 10);
}

TEST_CASE("wrong expected size fails decompression") {
    const auto compressed = store::zstd_compress(make_random(1000, 4), 3);
    CHECK_THROWS(store::zstd_decompress(compressed, 999));
}

TEST_CASE("garbage input fails cleanly") {
    const auto garbage = make_random(500, 5);
    CHECK_THROWS(store::zstd_decompress(garbage, 500));
}
