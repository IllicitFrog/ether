#include "ether/sync/jwt.hpp"

#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <stdexcept>

namespace ether::sync {

namespace {

// RFC 4648 §5 without '=' padding: JWT/JOSE base64url.
std::string base64url_encode(const unsigned char* data, std::size_t len) {
    static constexpr char kAlphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string out;
    out.reserve((len * 4 + 2) / 3);
    for (std::size_t i = 0; i < len; i += 3) {
        const std::size_t n = std::min<std::size_t>(3, len - i);
        const unsigned triple = static_cast<unsigned>(data[i]) << 16 |
                                (n > 1 ? static_cast<unsigned>(data[i + 1]) : 0u) << 8 |
                                (n > 2 ? static_cast<unsigned>(data[i + 2]) : 0u);
        out += kAlphabet[(triple >> 18) & 0x3F];
        out += kAlphabet[(triple >> 12) & 0x3F];
        if (n > 1) {
            out += kAlphabet[(triple >> 6) & 0x3F];
        }
        if (n > 2) {
            out += kAlphabet[triple & 0x3F];
        }
    }
    return out;
}

} // namespace

std::string make_hs256_jwt(std::string_view secret, std::string_view payload_json) {
    const std::string_view header_json = R"({"alg":"HS256","typ":"JWT"})";
    const std::string header = base64url_encode(
        reinterpret_cast<const unsigned char*>(header_json.data()), header_json.size());
    const std::string payload = base64url_encode(
        reinterpret_cast<const unsigned char*>(payload_json.data()), payload_json.size());
    const std::string signing_input = header + '.' + payload;

    unsigned char md[EVP_MAX_MD_SIZE];
    unsigned int len = 0;
    if (HMAC(EVP_sha256(), secret.data(), static_cast<int>(secret.size()),
             reinterpret_cast<const unsigned char*>(signing_input.data()), signing_input.size(), md,
             &len) == nullptr) {
        throw std::runtime_error{"HMAC-SHA256 failed"};
    }
    return signing_input + '.' + base64url_encode(md, len);
}

} // namespace ether::sync
