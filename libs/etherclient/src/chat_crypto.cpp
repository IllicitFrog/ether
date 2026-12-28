#include "ether/client/chat_crypto.hpp"

#include <openssl/ec.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/kdf.h>
#include <openssl/rand.h>
#include <openssl/x509.h>

#include <array>
#include <cstring>
#include <stdexcept>

namespace ether::client {

namespace {

constexpr int kKeyBytes = 32;
constexpr int kTagBytes = 16;
constexpr int kIvBytes = 12;

int b64_value(char c) {
    if (c >= 'A' && c <= 'Z')
        return c - 'A';
    if (c >= 'a' && c <= 'z')
        return c - 'a' + 26;
    if (c >= '0' && c <= '9')
        return c - '0' + 52;
    if (c == '+')
        return 62;
    if (c == '/')
        return 63;
    return -1;
}

std::vector<std::byte> b64_bytes(std::string_view text) {
    std::vector<std::byte> out;
    int buffer = 0;
    int bits = 0;
    for (const char c : text) {
        if (c == '=')
            break;
        const int value = b64_value(c);
        if (value < 0)
            throw std::runtime_error{"bad base64"};
        buffer = buffer << 6 | value;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<std::byte>((buffer >> bits) & 0xff));
        }
    }
    return out;
}

constexpr char kB64Chars[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

std::string b64_text(const std::vector<std::byte>& bytes) {
    std::string out;
    int buffer = 0;
    int bits = 0;
    for (const std::byte b : bytes) {
        buffer = buffer << 8 | std::to_integer<int>(b);
        bits += 8;
        while (bits >= 6) {
            bits -= 6;
            out += kB64Chars[(buffer >> bits) & 0x3f];
        }
    }
    if (bits > 0) {
        out += kB64Chars[(buffer << (6 - bits)) & 0x3f];
    }
    while (out.size() % 4 != 0) {
        out += '=';
    }
    return out;
}

// GCM core shared by bags and messages: key is raw 32 bytes, plaintext is
// sealed with a fresh 12-byte iv; decryption takes the iv as base64.
std::vector<std::byte> gcm_open(const std::vector<std::byte>& key,
                                const std::vector<std::byte>& blob,
                                const std::vector<std::byte>& iv,
                                const std::vector<std::byte>& aad) {
    if (key.size() != kKeyBytes || iv.size() != kIvBytes ||
        blob.size() < static_cast<std::size_t>(kTagBytes)) {
        throw std::runtime_error{"chat decryption input invalid"};
    }
    const std::size_t ct_size = blob.size() - kTagBytes;
    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    if (ctx == nullptr) {
        throw std::runtime_error{"EVP_CIPHER_CTX_new failed"};
    }
    std::vector<std::byte> out(ct_size);
    try {
        if (EVP_DecryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, nullptr, nullptr) != 1 ||
            EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, kIvBytes, nullptr) != 1 ||
            EVP_DecryptInit_ex(ctx, nullptr, nullptr,
                               reinterpret_cast<const unsigned char*>(key.data()),
                               reinterpret_cast<const unsigned char*>(iv.data())) != 1) {
            throw std::runtime_error{"aes-gcm init failed"};
        }
        int length = 0;
        if (!aad.empty() && EVP_DecryptUpdate(ctx, nullptr, &length,
                                              reinterpret_cast<const unsigned char*>(aad.data()),
                                              static_cast<int>(aad.size())) != 1) {
            throw std::runtime_error{"aes-gcm aad failed"};
        }
        if (ct_size > 0 &&
            EVP_DecryptUpdate(ctx, reinterpret_cast<unsigned char*>(out.data()), &length,
                              reinterpret_cast<const unsigned char*>(blob.data()),
                              static_cast<int>(ct_size)) != 1) {
            throw std::runtime_error{"aes-gcm decrypt failed"};
        }
        std::array<unsigned char, kTagBytes> tag{};
        std::memcpy(tag.data(), blob.data() + ct_size, kTagBytes);
        unsigned char scratch[16] = {};
        if (EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_TAG, kTagBytes, tag.data()) != 1 ||
            EVP_DecryptFinal_ex(ctx, scratch, &length) != 1) {
            throw std::runtime_error{"decryption failed — wrong key or corrupted data"};
        }
    } catch (...) {
        EVP_CIPHER_CTX_free(ctx);
        throw;
    }
    EVP_CIPHER_CTX_free(ctx);
    return out;
}

chat_sealed gcm_seal(const std::vector<std::byte>& key, const std::vector<std::byte>& plaintext,
                     const std::vector<std::byte>& aad) {
    if (key.size() != kKeyBytes) {
        throw std::runtime_error{"chat encryption needs a 32-byte key"};
    }
    std::vector<std::byte> iv(kIvBytes);
    if (RAND_bytes(reinterpret_cast<unsigned char*>(iv.data()), kIvBytes) != 1) {
        throw std::runtime_error{"rand failed"};
    }
    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    if (ctx == nullptr) {
        throw std::runtime_error{"EVP_CIPHER_CTX_new failed"};
    }
    std::vector<std::byte> out(plaintext.size() + kTagBytes);
    try {
        if (EVP_EncryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, nullptr, nullptr) != 1 ||
            EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, kIvBytes, nullptr) != 1 ||
            EVP_EncryptInit_ex(ctx, nullptr, nullptr,
                               reinterpret_cast<const unsigned char*>(key.data()),
                               reinterpret_cast<const unsigned char*>(iv.data())) != 1) {
            throw std::runtime_error{"aes-gcm init failed"};
        }
        int length = 0;
        if (!aad.empty() && EVP_EncryptUpdate(ctx, nullptr, &length,
                                              reinterpret_cast<const unsigned char*>(aad.data()),
                                              static_cast<int>(aad.size())) != 1) {
            throw std::runtime_error{"aes-gcm aad failed"};
        }
        if (!plaintext.empty() &&
            EVP_EncryptUpdate(ctx, reinterpret_cast<unsigned char*>(out.data()), &length,
                              reinterpret_cast<const unsigned char*>(plaintext.data()),
                              static_cast<int>(plaintext.size())) != 1) {
            throw std::runtime_error{"aes-gcm encrypt failed"};
        }
        int final_length = 0;
        if (EVP_EncryptFinal_ex(ctx,
                                reinterpret_cast<unsigned char*>(out.data()) +
                                    static_cast<std::size_t>(length),
                                &final_length) != 1) {
            throw std::runtime_error{"aes-gcm finalize failed"};
        }
        const std::size_t total =
            static_cast<std::size_t>(length) + static_cast<std::size_t>(final_length);
        if (EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_GET_TAG, kTagBytes,
                                reinterpret_cast<unsigned char*>(out.data()) + total) != 1) {
            throw std::runtime_error{"aes-gcm get tag failed"};
        }
        out.resize(total + kTagBytes);
    } catch (...) {
        EVP_CIPHER_CTX_free(ctx);
        throw;
    }
    EVP_CIPHER_CTX_free(ctx);
    return chat_sealed{b64_text(out), b64_text(iv)};
}

EVP_PKEY* import_private_pkcs8(const std::vector<std::byte>& der) {
    const unsigned char* p = reinterpret_cast<const unsigned char*>(der.data());
    EVP_PKEY* key = d2i_AutoPrivateKey(nullptr, &p, static_cast<long>(der.size()));
    if (key == nullptr) {
        throw std::runtime_error{"bad private key"};
    }
    return key;
}

EVP_PKEY* import_public_spki(const std::vector<std::byte>& der) {
    const unsigned char* p = reinterpret_cast<const unsigned char*>(der.data());
    EVP_PKEY* key = d2i_PUBKEY(nullptr, &p, static_cast<long>(der.size()));
    if (key == nullptr) {
        throw std::runtime_error{"bad public key"};
    }
    return key;
}

} // namespace

namespace {

// "<prefix>:<conversation id>" as bytes — the conversation-bound AAD shape.
std::vector<std::byte> aad_prefix(std::string_view prefix, std::string_view conversation_id) {
    const std::string aad = std::string{prefix} + std::string{conversation_id};
    return std::vector<std::byte>(reinterpret_cast<const std::byte*>(aad.data()),
                                  reinterpret_cast<const std::byte*>(aad.data()) + aad.size());
}

// The conversation-bound AAD bodies and attachments seal under.
std::vector<std::byte> chat_aad(std::string_view conversation_id) {
    return aad_prefix("ether-chat:", conversation_id);
}

// Call signaling seals under a sibling prefix: a message body can never be
// replayed as a signal, or the other way around.
std::vector<std::byte> call_aad(std::string_view conversation_id) {
    return aad_prefix("ether-call:", conversation_id);
}

// ECDH(my private key, peer public key) shared secret, 32 bytes.
std::vector<std::byte> ecdh_shared(const std::vector<std::byte>& my_private_pkcs8,
                                   std::string_view peer_spki_b64) {
    const auto peer_der = b64_bytes(peer_spki_b64);
    EVP_PKEY* priv = import_private_pkcs8(my_private_pkcs8);
    EVP_PKEY* peer = import_public_spki(peer_der);
    std::vector<std::byte> secret;
    EVP_PKEY_CTX* ctx = EVP_PKEY_CTX_new(priv, nullptr);
    try {
        std::size_t len = 0;
        if (ctx == nullptr || EVP_PKEY_derive_init(ctx) != 1 ||
            EVP_PKEY_derive_set_peer(ctx, peer) != 1 || EVP_PKEY_derive(ctx, nullptr, &len) != 1) {
            throw std::runtime_error{"ecdh init failed"};
        }
        secret.resize(len);
        if (EVP_PKEY_derive(ctx, reinterpret_cast<unsigned char*>(secret.data()), &len) != 1) {
            throw std::runtime_error{"ecdh derive failed"};
        }
        secret.resize(len);
    } catch (...) {
        EVP_PKEY_CTX_free(ctx);
        EVP_PKEY_free(priv);
        EVP_PKEY_free(peer);
        throw;
    }
    EVP_PKEY_CTX_free(ctx);
    EVP_PKEY_free(priv);
    EVP_PKEY_free(peer);
    return secret;
}

// HKDF-SHA-256 over the ECDH secret (salt = conversation id, info =
// "ether-chat-ck"): the wrap key both sides of the ECDH derive independently.
std::vector<std::byte> chat_wrap_key(const std::vector<std::byte>& ecdh_secret,
                                     std::string_view conversation_id) {
    EVP_PKEY_CTX* ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_HKDF, nullptr);
    if (ctx == nullptr) {
        throw std::runtime_error{"hkdf ctx failed"};
    }
    std::vector<std::byte> out(kKeyBytes);
    try {
        if (EVP_PKEY_derive_init(ctx) != 1 || EVP_PKEY_CTX_set_hkdf_md(ctx, EVP_sha256()) != 1 ||
            EVP_PKEY_CTX_set1_hkdf_salt(
                ctx, reinterpret_cast<const unsigned char*>(conversation_id.data()),
                static_cast<int>(conversation_id.size())) != 1 ||
            EVP_PKEY_CTX_set1_hkdf_key(ctx,
                                       reinterpret_cast<const unsigned char*>(ecdh_secret.data()),
                                       static_cast<int>(ecdh_secret.size())) != 1 ||
            EVP_PKEY_CTX_add1_hkdf_info(
                ctx, reinterpret_cast<const unsigned char*>("ether-chat-ck"), 13) != 1) {
            throw std::runtime_error{"hkdf setup failed"};
        }
        std::size_t len = out.size(); // HKDF needs the requested length up front
        if (EVP_PKEY_derive(ctx, reinterpret_cast<unsigned char*>(out.data()), &len) != 1) {
            throw std::runtime_error{"hkdf derive failed"};
        }
    } catch (...) {
        EVP_PKEY_CTX_free(ctx);
        throw;
    }
    EVP_PKEY_CTX_free(ctx);
    return out;
}

} // namespace

std::vector<std::byte> unwrap_conversation_key(const std::vector<std::byte>& my_private_pkcs8,
                                               std::string_view wrapped_by_spki_b64,
                                               std::string_view blob_b64, std::string_view iv_b64,
                                               std::string_view conversation_id) {
    const auto secret = ecdh_shared(my_private_pkcs8, wrapped_by_spki_b64);
    const auto wrap_key = chat_wrap_key(secret, conversation_id);
    const auto blob = b64_bytes(blob_b64);
    const auto iv = b64_bytes(iv_b64);
    std::vector<std::byte> ck = gcm_open(wrap_key, blob, iv, std::vector<std::byte>{});
    if (ck.size() != kKeyBytes) {
        throw std::runtime_error{"unwrapped key has the wrong size"};
    }
    return ck;
}

chat_sealed wrap_conversation_key(const std::vector<std::byte>& my_private_pkcs8,
                                  std::string_view peer_spki_b64,
                                  const std::vector<std::byte>& conversation_key,
                                  std::string_view conversation_id) {
    const auto secret = ecdh_shared(my_private_pkcs8, peer_spki_b64);
    const auto wrap_key = chat_wrap_key(secret, conversation_id);
    return gcm_seal(wrap_key, conversation_key, std::vector<std::byte>{});
}

std::string open_chat_message(const std::vector<std::byte>& conversation_key,
                              std::string_view conversation_id, std::string_view blob_b64,
                              std::string_view iv_b64) {
    const auto plain = open_chat_bytes(conversation_key, conversation_id, blob_b64, iv_b64);
    return std::string{reinterpret_cast<const char*>(plain.data()), plain.size()};
}

chat_sealed seal_chat_message(const std::vector<std::byte>& conversation_key,
                              std::string_view conversation_id, std::string_view text) {
    const std::vector<std::byte> plain(reinterpret_cast<const std::byte*>(text.data()),
                                       reinterpret_cast<const std::byte*>(text.data()) +
                                           text.size());
    return seal_chat_bytes(conversation_key, conversation_id, plain);
}

std::vector<std::byte> open_chat_bytes(const std::vector<std::byte>& conversation_key,
                                       std::string_view conversation_id, std::string_view blob_b64,
                                       std::string_view iv_b64) {
    return gcm_open(conversation_key, b64_bytes(blob_b64), b64_bytes(iv_b64),
                    chat_aad(conversation_id));
}

chat_sealed seal_chat_bytes(const std::vector<std::byte>& conversation_key,
                            std::string_view conversation_id,
                            const std::vector<std::byte>& plaintext) {
    return gcm_seal(conversation_key, plaintext, chat_aad(conversation_id));
}

std::vector<std::byte> open_call_bytes(const std::vector<std::byte>& conversation_key,
                                       std::string_view conversation_id, std::string_view blob_b64,
                                       std::string_view iv_b64) {
    return gcm_open(conversation_key, b64_bytes(blob_b64), b64_bytes(iv_b64),
                    call_aad(conversation_id));
}

chat_sealed seal_call_bytes(const std::vector<std::byte>& conversation_key,
                            std::string_view conversation_id,
                            const std::vector<std::byte>& plaintext) {
    return gcm_seal(conversation_key, plaintext, call_aad(conversation_id));
}

} // namespace ether::client
