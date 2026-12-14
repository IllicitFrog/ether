#pragma once

// The web chat's end-to-end encryption, reimplemented over OpenSSL so the
// tray can read and send: an ECDH P-256 identity per user (private key as
// PKCS8, public as SPKI base64), conversation keys wrapped per member under
// HKDF-SHA-256 of the ECDH secret (salt = conversation id, info =
// "ether-chat-ck"), messages sealed AES-256-GCM with the conversation key and
// the AAD "ether-chat:<conversation id>" — byte-for-byte identical to
// apps/web/src/chat-crypto.ts.

#include <cstdint>
#include <string>
#include <vector>

namespace ether::client {

struct chat_sealed {
    std::string blob; // base64 ciphertext||tag
    std::string iv;   // base64 12-byte nonce
};

// ECDH(my private key, peer public key) shared secret, 32 bytes.
std::vector<std::byte> ecdh_shared(const std::vector<std::byte>& my_private_pkcs8,
                                   std::string_view peer_spki_b64);

// HKDF-SHA-256 expand over the ECDH secret: 32-byte conversation wrap key.
std::vector<std::byte> chat_wrap_key(const std::vector<std::byte>& ecdh_secret,
                                     std::string_view conversation_id);

// Unwraps a key bag addressed to this user: returns the raw 32-byte
// conversation key. Throws on mismatch — a bag wrapped for a key the caller
// does not hold cannot be opened.
std::vector<std::byte> unwrap_conversation_key(const std::vector<std::byte>& my_private_pkcs8,
                                               std::string_view wrapped_by_spki_b64,
                                               std::string_view blob_b64, std::string_view iv_b64,
                                               std::string_view conversation_id);

// Wraps the raw conversation key for a peer (bag top-ups on send).
chat_sealed wrap_conversation_key(const std::vector<std::byte>& my_private_pkcs8,
                                  std::string_view peer_spki_b64,
                                  const std::vector<std::byte>& conversation_key,
                                  std::string_view conversation_id);

// Messages: AES-256-GCM under the conversation key with the conversation id
// as AAD. Plaintext is UTF-8 chat text.
std::string open_chat_message(const std::vector<std::byte>& conversation_key,
                              std::string_view conversation_id, std::string_view blob_b64,
                              std::string_view iv_b64);
chat_sealed seal_chat_message(const std::vector<std::byte>& conversation_key,
                              std::string_view conversation_id, std::string_view text);

} // namespace ether::client
