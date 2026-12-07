#include "ether/auth/password.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>

#include <argon2.h>
#include <openssl/rand.h>

namespace ether::auth {

std::string hash_password(std::string_view password, const password_params& params) {
    std::array<std::uint8_t, 16> salt{};
    if (RAND_bytes(salt.data(), static_cast<int>(salt.size())) != 1) {
        throw std::runtime_error{"RAND_bytes failed"};
    }

    std::array<char, 512> encoded{};
    const int rc = argon2id_hash_encoded(params.time_cost, params.memory_kib, params.parallelism,
                                         password.data(), password.size(), salt.data(), salt.size(),
                                         32, encoded.data(), encoded.size());
    if (rc != ARGON2_OK) {
        throw std::runtime_error{std::string{"argon2id_hash_encoded failed: "} +
                                 argon2_error_message(rc)};
    }
    return std::string{encoded.data()};
}

bool verify_password(std::string_view password, std::string_view encoded) {
    const std::string stored{encoded};
    const int rc = argon2id_verify(stored.c_str(), password.data(), password.size());
    return rc == ARGON2_OK;
}

} // namespace ether::auth
