// Pure fediverse-protocol tests: HTTP Signature sign/verify round-trips and
// the tamper cases the verifier exists to reject. No database, no network.
#include <ether/sync/httpsig.hpp>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

namespace fsig = ether::sync::httpsig;

namespace {

constexpr std::string_view kDate = "Tue, 23 Dec 2026 10:00:00 GMT";
constexpr std::string_view kBody = R"({"type":"Follow","object":"https://you.example/users/alice"})";
constexpr std::string_view kPath = "/fediverse/inbox";
constexpr std::string_view kHost = "you.example";
constexpr std::string_view kKeyId = "https://remote.example/users/eva#main-key";

} // namespace

TEST_CASE("actor keypairs generate distinct usable RSA PEM pairs") {
    const auto first = fsig::generate_actor_keypair();
    const auto second = fsig::generate_actor_keypair();
    CHECK(first.public_pem.starts_with("-----BEGIN PUBLIC KEY-----"));
    CHECK(first.private_pem.starts_with("-----BEGIN PRIVATE KEY-----"));
    CHECK(first.public_pem != second.public_pem);
}

TEST_CASE("signed inbox requests verify, tampering fails") {
    const auto keys = fsig::generate_actor_keypair();
    const auto digest = fsig::digest_header(kBody);
    const auto signature =
        fsig::sign_request("post", kPath, kHost, kDate, digest, kKeyId, keys.private_pem);

    // The happy path: same pieces, same key.
    CHECK(fsig::verify_request(signature, "post", kPath, kHost, kDate, digest, kBody,
                               keys.public_pem));

    // Tampered body: digest check rejects before crypto even runs.
    CHECK_FALSE(fsig::verify_request(signature, "post", kPath, kHost, kDate, digest,
                                     R"({"type":"Follow","object":"https://evil.example/"})",
                                     keys.public_pem));

    // Missing digest header value: body integrity is not optional.
    CHECK_FALSE(fsig::verify_request(signature, "post", kPath, kHost, kDate, "", kBody,
                                     keys.public_pem));

    // Tampered path or method: the signing string no longer matches.
    CHECK_FALSE(fsig::verify_request(signature, "post", "/fediverse/other", kHost, kDate, digest,
                                     kBody, keys.public_pem));
    CHECK_FALSE(fsig::verify_request(signature, "Post ", kPath, kHost, kDate, digest, kBody,
                                     keys.public_pem));

    // Spoofed Date: the route checks freshness, the verifier checks integrity.
    CHECK_FALSE(fsig::verify_request(signature, "post", kPath, kHost,
                                     "Tue, 23 Dec 2025 10:00:00 GMT", digest, kBody,
                                     keys.public_pem));

    // Signed by someone else: keyId spoofing without the private key fails.
    const auto other = fsig::generate_actor_keypair();
    CHECK_FALSE(fsig::verify_request(signature, "post", kPath, kHost, kDate, digest, kBody,
                                     other.public_pem));

    // Garbage signatures: rejected, not thrown.
    CHECK_FALSE(fsig::verify_request("signature=\"not-base64!!\"", "post", kPath, kHost, kDate,
                                     digest, kBody, keys.public_pem));
    CHECK_FALSE(fsig::verify_request("", "post", kPath, kHost, kDate, digest, kBody,
                                     keys.public_pem));
}

TEST_CASE("digest header is deterministic and body-sensitive") {
    CHECK(fsig::digest_header(kBody) == fsig::digest_header(kBody));
    CHECK(fsig::digest_header(kBody).starts_with("SHA-256="));
    CHECK(fsig::digest_header(kBody) != fsig::digest_header("other body"));
}
