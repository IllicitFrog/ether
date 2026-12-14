#include "ether/client/vault_crypto.hpp"

#include <openssl/evp.h>

#include <array>
#include <cstring>

namespace ether::client {

namespace {

constexpr int kTagBytes = 16;
constexpr int kKeyBytes = 32;

int hex_value(char c) {
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

std::vector<std::byte> hex_bytes(std::string_view hex) {
    if (hex.size() % 2 != 0) {
        throw std::runtime_error{"bad hex salt"};
    }
    std::vector<std::byte> out;
    out.reserve(hex.size() / 2);
    for (std::size_t i = 0; i < hex.size(); i += 2) {
        const int high = hex_value(hex[i]);
        const int low = hex_value(hex[i + 1]);
        if (high < 0 || low < 0) {
            throw std::runtime_error{"bad hex salt"};
        }
        out.push_back(static_cast<std::byte>(high * 16 + low));
    }
    return out;
}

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

// Standard base64 with padding (what the web's btoa/atob produce).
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

} // namespace

std::string seal_text(const std::vector<std::byte>& key, std::string_view plaintext,
                      std::string_view iv_b64) {
    if (key.size() != kKeyBytes) {
        throw std::runtime_error{"vault seal needs a 32-byte key"};
    }
    const auto iv = b64_bytes(iv_b64);
    if (iv.size() != 12) {
        throw std::runtime_error{"the iv must be 12 bytes"};
    }
    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    if (ctx == nullptr) {
        throw std::runtime_error{"EVP_CIPHER_CTX_new failed"};
    }
    std::vector<std::byte> out(plaintext.size() + kTagBytes);
    try {
        if (EVP_EncryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, nullptr, nullptr) != 1 ||
            EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, static_cast<int>(iv.size()),
                                nullptr) != 1 ||
            EVP_EncryptInit_ex(ctx, nullptr, nullptr,
                               reinterpret_cast<const unsigned char*>(key.data()),
                               reinterpret_cast<const unsigned char*>(iv.data())) != 1) {
            throw std::runtime_error{"aes-gcm init failed"};
        }
        int length = 0;
        if (!plaintext.empty() &&
            EVP_EncryptUpdate(ctx, reinterpret_cast<unsigned char*>(out.data()), &length,
                              reinterpret_cast<const unsigned char*>(plaintext.data()),
                              static_cast<int>(plaintext.size())) != 1) {
            throw std::runtime_error{"aes-gcm encrypt failed"};
        }
        const std::size_t encrypted = static_cast<std::size_t>(length);
        int final_length = 0;
        if (EVP_EncryptFinal_ex(ctx, reinterpret_cast<unsigned char*>(out.data()) + encrypted,
                                &final_length) != 1) {
            throw std::runtime_error{"aes-gcm finalize failed"};
        }
        const std::size_t total = encrypted + static_cast<std::size_t>(final_length);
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
    return b64_text(out);
}

std::vector<std::byte> derive_vault_key(std::string_view password, std::string_view salt_hex,
                                        std::int64_t iterations) {
    if (iterations < 1) {
        throw std::runtime_error{"bad iteration count"};
    }
    const auto salt = hex_bytes(salt_hex);
    std::vector<std::byte> key(kKeyBytes);
    if (PKCS5_PBKDF2_HMAC(password.data(), static_cast<int>(password.size()),
                          reinterpret_cast<const unsigned char*>(salt.data()),
                          static_cast<int>(salt.size()), static_cast<int>(iterations), EVP_sha256(),
                          kKeyBytes, reinterpret_cast<unsigned char*>(key.data())) != 1) {
        throw std::runtime_error{"pbkdf2 failed"};
    }
    return key;
}

// Raw-byte open used by open_sealed_text.
std::vector<std::byte> open_sealed(const std::vector<std::byte>& key, std::string_view blob_b64,
                                   std::string_view iv_b64) {
    if (key.size() != kKeyBytes) {
        throw std::runtime_error{"vault open needs a 32-byte key"};
    }
    const auto sealed = b64_bytes(blob_b64);
    const auto iv = b64_bytes(iv_b64);
    if (sealed.size() < kTagBytes) {
        throw std::runtime_error{"sealed blob too short"};
    }
    const std::size_t ct_size = sealed.size() - kTagBytes;
    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    if (ctx == nullptr) {
        throw std::runtime_error{"EVP_CIPHER_CTX_new failed"};
    }
    std::vector<std::byte> out(ct_size);
    try {
        if (EVP_DecryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, nullptr, nullptr) != 1 ||
            EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, static_cast<int>(iv.size()),
                                nullptr) != 1 ||
            EVP_DecryptInit_ex(ctx, nullptr, nullptr,
                               reinterpret_cast<const unsigned char*>(key.data()),
                               reinterpret_cast<const unsigned char*>(iv.data())) != 1) {
            throw std::runtime_error{"aes-gcm init failed"};
        }
        int length = 0;
        if (ct_size > 0 &&
            EVP_DecryptUpdate(ctx, reinterpret_cast<unsigned char*>(out.data()), &length,
                              reinterpret_cast<const unsigned char*>(sealed.data()),
                              static_cast<int>(ct_size)) != 1) {
            throw std::runtime_error{"aes-gcm decrypt failed"};
        }
        std::array<unsigned char, kTagBytes> tag{};
        std::memcpy(tag.data(), sealed.data() + ct_size, kTagBytes);
        unsigned char scratch[16] = {};
        if (EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_TAG, kTagBytes, tag.data()) != 1 ||
            EVP_DecryptFinal_ex(ctx, scratch, &length) != 1) {
            throw std::runtime_error{"vault decryption failed — wrong password or corrupted data"};
        }
    } catch (...) {
        EVP_CIPHER_CTX_free(ctx);
        throw;
    }
    EVP_CIPHER_CTX_free(ctx);
    return out;
}

// The web seals and stores base64 strings; expose the plaintext.
std::string open_sealed_text(const std::vector<std::byte>& key, std::string_view blob_b64,
                             std::string_view iv_b64) {
    const auto plain = open_sealed(key, blob_b64, iv_b64);
    return std::string{reinterpret_cast<const char*>(plain.data()), plain.size()};
}

} // namespace ether::client
