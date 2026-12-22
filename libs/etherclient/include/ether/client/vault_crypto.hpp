#pragma once

// The web vault's crypto, reimplemented over OpenSSL so the tray can unlock
// and read the same vault: PBKDF2-HMAC-SHA-256 into AES-256-GCM, sealed blobs
// base64'd as ciphertext || 16-byte tag, no AAD — byte-for-byte identical to
// apps/web/src/vault-crypto.ts.

#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace ether::client {

// PBKDF2-HMAC-SHA-256 over the UTF-8 password with the hex salt.
std::vector<std::byte> derive_vault_key(std::string_view password, std::string_view salt_hex,
                                        std::int64_t iterations);

// AES-256-GCM decrypt of a web-sealed blob (base64 ciphertext||tag).
// Returns the plaintext; throws std::runtime_error on authentication failure
// or bad input.
std::string open_sealed_text(const std::vector<std::byte>& key, std::string_view blob_b64,
                             std::string_view iv_b64);

// Seal in the same wire format (base64 of ciphertext||tag) — used by the
// round-trip tests and, later, by tray-side entry editing.
std::string seal_text(const std::vector<std::byte>& key, std::string_view plaintext,
                      std::string_view iv_b64);

// One decrypted vault entry — the JSON payload the web seals per item.
struct vault_entry {
    std::string title;
    std::string url;
    std::string username;
    std::string secret;
    std::string notes;
};

// Decrypts an item row's blob/iv into an entry. Throws on authentication
// failure; missing fields come back empty.
vault_entry open_vault_entry(const std::vector<std::byte>& key, std::string_view blob_b64,
                             std::string_view iv_b64);

// True when the key opens the vault's check blob (the vaults row's
// check_blob: a JSON {"blob","iv"} seal of a known constant). The unlock
// test — run before touching any item; a wrong password just returns false.
bool verify_vault_key(const std::vector<std::byte>& key, std::string_view check_blob_json);

} // namespace ether::client
