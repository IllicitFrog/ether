#include <array>
#include <catch2/catch_test_macros.hpp>
#include <vector>

#include <ether/content/hash.hpp>
#include <ether/store/crypt.hpp>

namespace {

namespace store = ether::store;

const store::master_key kKey{std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4}};

} // namespace

TEST_CASE("hkdf is deterministic and bound to salt and info") {
    const auto ikm = std::vector<std::byte>(22, std::byte{0x0b});
    const std::array<std::byte, 4> info{std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4}};

    const auto a = store::hkdf_sha256(ikm, "salt-a", info);
    const auto b = store::hkdf_sha256(ikm, "salt-a", info);
    const auto other_salt = store::hkdf_sha256(ikm, "salt-b", info);
    const auto other_info = store::hkdf_sha256(ikm, "salt-a", std::array<std::byte, 4>{});

    CHECK(a == b);
    CHECK(a != other_salt);
    CHECK(a != other_info);
}

TEST_CASE("aead round-trips") {
    const store::aead seal{kKey};
    const auto context = store::hash_bytes(store::as_bytes("context"));
    const auto plain = std::vector<std::byte>(1000, std::byte{'z'});

    const auto sealed = seal.seal(plain, std::span<const std::byte>{context});
    CHECK(sealed.size() == plain.size() + store::aead::tag_size);
    CHECK(seal.open(sealed, std::span<const std::byte>{context}) == plain);
}

TEST_CASE("equal plaintext seals to equal ciphertext") {
    const store::aead seal{kKey};
    const auto context = store::hash_bytes(store::as_bytes("same"));
    const auto plain = std::vector<std::byte>(500, std::byte{'q'});

    CHECK(seal.seal(plain, std::span<const std::byte>{context}) ==
          seal.seal(plain, std::span<const std::byte>{context}));
}

TEST_CASE("tampered ciphertext fails authentication") {
    const store::aead seal{kKey};
    const auto context = store::hash_bytes(store::as_bytes("tamper"));
    auto sealed =
        seal.seal(std::vector<std::byte>(300, std::byte{'t'}), std::span<const std::byte>{context});

    sealed[10] = sealed[10] ^ std::byte{0x01};
    CHECK_THROWS(seal.open(sealed, std::span<const std::byte>{context}));
}

TEST_CASE("wrong context fails authentication") {
    const store::aead seal{kKey};
    const auto context_a = store::hash_bytes(store::as_bytes("ctx-a"));
    const auto context_b = store::hash_bytes(store::as_bytes("ctx-b"));
    const auto sealed = seal.seal(std::vector<std::byte>(300, std::byte{'u'}),
                                  std::span<const std::byte>{context_a});

    CHECK_THROWS(seal.open(sealed, std::span<const std::byte>{context_b}));
}

TEST_CASE("wrong master key fails authentication") {
    const store::aead seal{kKey};
    const store::aead other{store::master_key{}};
    const auto context = store::hash_bytes(store::as_bytes("key-swap"));
    const auto sealed =
        seal.seal(std::vector<std::byte>(100, std::byte{'k'}), std::span<const std::byte>{context});

    CHECK_THROWS(other.open(sealed, std::span<const std::byte>{context}));
}
