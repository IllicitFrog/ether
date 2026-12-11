#pragma once

#include <string>
#include <string_view>

namespace ether::sync {

// Compact HS256 JWT: header {"alg":"HS256","typ":"JWT"} + `payload_json`
// (must already be serialized JSON, e.g. {"payload":{...},"exp":...}),
// both base64url without padding and joined by '.', plus the HMAC-SHA256
// signature of "header.payload", base64url too. Throws std::runtime_error
// if OpenSSL's HMAC fails (never expected).
std::string make_hs256_jwt(std::string_view secret, std::string_view payload_json);

} // namespace ether::sync
