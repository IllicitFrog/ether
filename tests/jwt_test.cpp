#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <ether/sync/jwt.hpp>

namespace {

namespace sync = ether::sync;

// Unpadded RFC 4648 §5 decode, so the test can read the payload back out.
std::string base64url_decode(std::string_view in) {
    static constexpr std::string_view kAlphabet =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    for (const char c : in) {
        if (c == '=') {
            throw std::runtime_error{"padded base64url is not a JWT segment"};
        }
    }
    std::vector<unsigned char> bytes;
    std::uint32_t buffer = 0;
    unsigned bits = 0;
    for (const char c : in) {
        const auto pos = kAlphabet.find(c);
        REQUIRE(pos != std::string_view::npos);
        buffer = buffer << 6 | static_cast<std::uint32_t>(pos);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            bytes.push_back(static_cast<unsigned char>((buffer >> bits) & 0xFF));
        }
    }
    return {bytes.begin(), bytes.end()};
}

std::vector<std::string> split_segments(const std::string& token) {
    std::vector<std::string> parts;
    std::size_t start = 0;
    while (true) {
        const auto dot = token.find('.', start);
        if (dot == std::string::npos) {
            parts.push_back(token.substr(start));
            break;
        }
        parts.push_back(token.substr(start, dot - start));
        start = dot + 1;
    }
    return parts;
}

} // namespace

// Vectors cross-checked with python3 (hmac + hashlib + base64, same
// header/payload bytes):
//   b64u(b'{"alg":"HS256","typ":"JWT"}') . b64u(payload) . b64u(HMAC-SHA256)
TEST_CASE("hs256 matches the known vector") {
    CHECK(sync::make_hs256_jwt("secret-at-least-16-chars",
                               R"({"payload":{"documentType":"word"},"exp":1700000000})") ==
          "eyJhbGciOiJIUzI1NiIsInR5cCI6IkpXVCJ9."
          "eyJwYXlsb2FkIjp7ImRvY3VtZW50VHlwZSI6IndvcmQifSwiZXhwIjoxNzAwMDAwMDAwfQ."
          "Rbl2tq45PLPky0aZflgxGMqro_3Z0gICMPwiVdoS4fg");
}

TEST_CASE("empty payload still signs the header segment") {
    CHECK(sync::make_hs256_jwt("another-secret-16ch", "") ==
          "eyJhbGciOiJIUzI1NiIsInR5cCI6IkpXVCJ9..Iw6n8o15ChBC0In4rsb7WYDba7rqY25wd4wp1rrHaCU");
}

TEST_CASE("jwt segments are unpadded base64url and decode back to the payload") {
    const std::string token =
        sync::make_hs256_jwt("ethertest", R"({"payload":{"title":"doc.docx"},"exp":123})");
    const auto segments = split_segments(token);
    REQUIRE(segments.size() == 3);
    CHECK(base64url_decode(segments[0]) == R"({"alg":"HS256","typ":"JWT"})");
    CHECK(base64url_decode(segments[1]) == R"({"payload":{"title":"doc.docx"},"exp":123})");
    CHECK(segments[2].size() == 43); // 256-bit HMAC = 32 bytes -> 43 base64url chars
}

TEST_CASE("distinct secrets and payloads produce distinct signatures") {
    const auto base = sync::make_hs256_jwt("ethertest", R"({"exp":1})");
    CHECK(sync::make_hs256_jwt("othertest", R"({"exp":1})") != base);
    CHECK(sync::make_hs256_jwt("ethertest", R"({"exp":2})") != base);
}
