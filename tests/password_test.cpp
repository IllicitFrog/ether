#include <catch2/catch_test_macros.hpp>
#include <string>

#include <ether/auth/password.hpp>

namespace {

namespace auth = ether::auth;

const auth::password_params kFast{.time_cost = 1, .memory_kib = 1024, .parallelism = 1};

} // namespace

TEST_CASE("argon2id hash and verify round-trip") {
    const auto hash = auth::hash_password("correct horse battery staple", kFast);
    CHECK(hash.starts_with("$argon2id$"));
    CHECK(auth::verify_password("correct horse battery staple", hash));
    CHECK_FALSE(auth::verify_password("wrong password", hash));
}

TEST_CASE("salts differ between calls") {
    const auto a = auth::hash_password("same-password", kFast);
    const auto b = auth::hash_password("same-password", kFast);
    CHECK(a != b);
}

TEST_CASE("malformed encoded strings fail verification without throwing") {
    CHECK_FALSE(auth::verify_password("x", "not-a-phc-string"));
    CHECK_FALSE(auth::verify_password("x", "$argon2id$v=19$m=1024,t=1,p=1$bad$bad"));
}
