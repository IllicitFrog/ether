#pragma once

#include <string>
#include <string_view>

namespace ether::sync::httpsig {

// RSA-2048 keypair for an ActivityPub actor, PEM-encoded. The private half is
// server-held signing material (the server is the speaker in HTTP Signatures);
// the public half ships in the actor document (keyId = actor#main-key).
struct actor_keys {
    std::string public_pem;
    std::string private_pem;
};
actor_keys generate_actor_keypair();

// Builds the outbound `Signature` header for a request: signs
// (request-target), host, date and digest with the actor's private key.
// `digest` is the SHA-256 body digest, base64 — the caller sets both the
// Date and Digest headers to exactly the values signed here.
std::string sign_request(std::string_view method, std::string_view path_with_query,
                         std::string_view host, std::string_view date,
                         std::string_view digest_base64, std::string_view key_id,
                         std::string_view private_key_pem);

// Verifies an inbound `Signature` header: the request's Digest header must
// match the raw body, then the signature is rebuilt in the sender's declared
// header order against the PEM public key fetched for its keyId. The Date
// freshness window is the route's job (clock-sensitive, needs no crypto).
[[nodiscard]] bool verify_request(std::string_view signature_header, std::string_view method,
                                  std::string_view path_with_query, std::string_view host,
                                  std::string_view date, std::string_view digest_header_value,
                                  std::string_view body, std::string_view public_key_pem);

// "SHA-256=<base64>" digest header value for a body.
std::string digest_header(std::string_view body);

} // namespace ether::sync::httpsig
