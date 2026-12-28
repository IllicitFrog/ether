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

// Unwraps a key bag addressed to this user: returns the raw 32-byte
// conversation key for the bag's era. Throws on mismatch — a bag wrapped for
// a key the caller does not hold cannot be opened.
std::vector<std::byte> unwrap_conversation_key(const std::vector<std::byte>& my_private_pkcs8,
                                               std::string_view wrapped_by_spki_b64,
                                               std::string_view blob_b64, std::string_view iv_b64,
                                               std::string_view conversation_id);

// Wraps the raw conversation key for a peer's current public key — how an
// era's key reaches every member.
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

// Attachments ride the same sealing as bodies, arbitrary bytes instead of
// text — identical to the web's sealAttachment/openAttachment.
std::vector<std::byte> open_chat_bytes(const std::vector<std::byte>& conversation_key,
                                       std::string_view conversation_id, std::string_view blob_b64,
                                       std::string_view iv_b64);
chat_sealed seal_chat_bytes(const std::vector<std::byte>& conversation_key,
                            std::string_view conversation_id,
                            const std::vector<std::byte>& plaintext);

// Call signaling seals under its own AAD ("ether-call:<cid>") so a message
// body can never be replayed as a signal — identical to the web's
// sealCallSignal/openCallSignal.
std::vector<std::byte> open_call_bytes(const std::vector<std::byte>& conversation_key,
                                       std::string_view conversation_id, std::string_view blob_b64,
                                       std::string_view iv_b64);
chat_sealed seal_call_bytes(const std::vector<std::byte>& conversation_key,
                            std::string_view conversation_id,
                            const std::vector<std::byte>& plaintext);

} // namespace ether::client
