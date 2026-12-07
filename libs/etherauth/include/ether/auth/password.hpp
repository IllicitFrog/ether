#pragma once

#include <string>
#include <string_view>

namespace ether::auth {

// argon2id cost parameters; defaults follow the design doc (m=64 MiB, t=3).
struct password_params {
    unsigned time_cost{3};
    unsigned memory_kib{64 * 1024};
    unsigned parallelism{1};
};

// PHC-encoded argon2id hash with a fresh random salt per call.
// Throws std::runtime_error on hashing failure.
std::string hash_password(std::string_view password, const password_params& params = {});

// Constant-work verification; false on mismatch, malformed input, or unknown
// encoding — never throws for bad encoded strings.
bool verify_password(std::string_view password, std::string_view encoded);

} // namespace ether::auth
