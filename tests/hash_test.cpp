#include <array>
#include <catch2/catch_test_macros.hpp>
#include <string>

#include <ether/content/hash.hpp>

namespace {

namespace store = ether::store;

} // namespace

TEST_CASE("blake3 matches the reference empty-input digest") {
    CHECK(store::hash_hex({}) ==
          "af1349b9f5f9a1a6a0404dea36dcc9499bcb25c9adc112b7cc9a93cae41f3262");
}

TEST_CASE("incremental hashing equals one-shot") {
    std::vector<std::byte> data;
    for (int i = 0; i < 1000; ++i) {
        data.push_back(static_cast<std::byte>(i % 251));
    }

    store::hasher h;
    h.update(std::span<const std::byte>{data}.subspan(0, 300));
    h.update(std::span<const std::byte>{data}.subspan(300, 400));
    h.update(std::span<const std::byte>{data}.subspan(700));
    const auto incremental = h.finish();

    CHECK(incremental == store::hash_bytes(data));
}

TEST_CASE("hex conversion round-trips") {
    const auto digest = store::hash_bytes(store::as_bytes("roundtrip"));
    CHECK(store::from_hex(store::to_hex(digest)) == digest);
}

TEST_CASE("invalid hex is rejected") {
    CHECK_THROWS(store::from_hex("zz"));
    CHECK_THROWS(store::from_hex("abc"));
    CHECK_THROWS(store::from_hex(std::string(65, '0')));
}

TEST_CASE("distinct inputs hash distinctly") {
    CHECK(store::hash_bytes(store::as_bytes("a")) != store::hash_bytes(store::as_bytes("b")));
}
