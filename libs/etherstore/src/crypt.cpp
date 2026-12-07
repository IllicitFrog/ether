#include "ether/store/crypt.hpp"

#include <algorithm>
#include <cstdint>

#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <stdexcept>
#include <string>

#include "ether/content/hash.hpp"

namespace ether::store {
namespace {

std::array<std::byte, 32> hmac_sha256(std::span<const std::byte> key,
                                      std::span<const std::byte> message) {
    std::array<unsigned char, 32> out{};
    unsigned int length = 0;
    const unsigned char* result = HMAC(EVP_sha256(), key.data(), static_cast<int>(key.size()),
                                       reinterpret_cast<const unsigned char*>(message.data()),
                                       message.size(), out.data(), &length);
    if (result == nullptr || length != out.size()) {
        throw std::runtime_error{"HMAC-SHA256 failed"};
    }
    std::array<std::byte, 32> bytes{};
    for (std::size_t i = 0; i < out.size(); ++i) {
        bytes[i] = static_cast<std::byte>(out[i]);
    }
    return bytes;
}

std::array<std::byte, 12> derive_nonce(std::span<const std::byte> ikm, std::string_view salt,
                                       std::span<const std::byte> info) {
    const auto okm = hkdf_sha256(ikm, salt, info);
    std::array<std::byte, 12> nonce{};
    for (std::size_t i = 0; i < nonce.size(); ++i) {
        nonce[i] = okm[i];
    }
    return nonce;
}

} // namespace

std::array<std::byte, 32> hkdf_sha256(std::span<const std::byte> ikm, std::string_view salt,
                                      std::span<const std::byte> info) {
    const auto prk = hmac_sha256(as_bytes(salt), ikm);

    std::array<std::byte, 32> okm{};
    std::vector<std::byte> block;
    std::uint8_t counter = 1;
    std::size_t filled = 0;
    while (filled < okm.size()) {
        block.clear();
        if (counter == 1) {
            // first block: empty T
        } else {
            block.insert(block.end(), okm.begin(),
                         okm.begin() + static_cast<std::ptrdiff_t>(filled));
        }
        block.insert(block.end(), info.begin(), info.end());
        block.push_back(static_cast<std::byte>(counter));

        const auto t = hmac_sha256(std::span<const std::byte>{prk}, block);
        const std::size_t take = std::min(t.size(), okm.size() - filled);
        for (std::size_t i = 0; i < take; ++i) {
            okm[filled + i] = t[i];
        }
        filled += take;
        ++counter;
    }
    return okm;
}

aead::aead(master_key key) : key_(key) {}

std::vector<std::byte> aead::seal(std::span<const std::byte> plaintext,
                                  std::span<const std::byte> context) const {
    const auto key = hkdf_sha256(std::span<const std::byte>{key_}, "ether-chunk-key/v1", context);
    const auto nonce =
        derive_nonce(std::span<const std::byte>{key_}, "ether-chunk-nonce/v1", context);

    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    if (ctx == nullptr) {
        throw std::runtime_error{"EVP_CIPHER_CTX_new failed"};
    }
    std::vector<std::byte> out(plaintext.size() + tag_size);
    try {
        if (EVP_EncryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, nullptr, nullptr) != 1 ||
            EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, static_cast<int>(nonce.size()),
                                nullptr) != 1 ||
            EVP_EncryptInit_ex(ctx, nullptr, nullptr,
                               reinterpret_cast<const unsigned char*>(key.data()),
                               reinterpret_cast<const unsigned char*>(nonce.data())) != 1) {
            throw std::runtime_error{"aes-gcm init failed"};
        }
        int length = 0;
        if (EVP_EncryptUpdate(ctx, reinterpret_cast<unsigned char*>(out.data()), &length,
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
        if (EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_GET_TAG, static_cast<int>(tag_size),
                                reinterpret_cast<unsigned char*>(out.data()) + total) != 1) {
            throw std::runtime_error{"aes-gcm get tag failed"};
        }
        out.resize(total + tag_size);
    } catch (...) {
        EVP_CIPHER_CTX_free(ctx);
        throw;
    }
    EVP_CIPHER_CTX_free(ctx);
    return out;
}

std::vector<std::byte> aead::open(std::span<const std::byte> ciphertext_and_tag,
                                  std::span<const std::byte> context) const {
    if (ciphertext_and_tag.size() < tag_size) {
        throw std::runtime_error{"ciphertext shorter than tag"};
    }
    const std::size_t encrypted = ciphertext_and_tag.size() - tag_size;
    const auto key = hkdf_sha256(std::span<const std::byte>{key_}, "ether-chunk-key/v1", context);
    const auto nonce =
        derive_nonce(std::span<const std::byte>{key_}, "ether-chunk-nonce/v1", context);

    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    if (ctx == nullptr) {
        throw std::runtime_error{"EVP_CIPHER_CTX_new failed"};
    }
    std::vector<std::byte> out(encrypted);
    try {
        std::vector<std::byte> tag(ciphertext_and_tag.end() - static_cast<std::ptrdiff_t>(tag_size),
                                   ciphertext_and_tag.end());
        if (EVP_DecryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, nullptr, nullptr) != 1 ||
            EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, static_cast<int>(nonce.size()),
                                nullptr) != 1 ||
            EVP_DecryptInit_ex(ctx, nullptr, nullptr,
                               reinterpret_cast<const unsigned char*>(key.data()),
                               reinterpret_cast<const unsigned char*>(nonce.data())) != 1) {
            throw std::runtime_error{"aes-gcm init failed"};
        }
        int length = 0;
        if (EVP_DecryptUpdate(ctx, reinterpret_cast<unsigned char*>(out.data()), &length,
                              reinterpret_cast<const unsigned char*>(ciphertext_and_tag.data()),
                              static_cast<int>(encrypted)) != 1) {
            throw std::runtime_error{"aes-gcm decrypt failed"};
        }
        if (EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_TAG, static_cast<int>(tag_size),
                                reinterpret_cast<unsigned char*>(tag.data())) != 1) {
            throw std::runtime_error{"aes-gcm set tag failed"};
        }
        int final_length = 0;
        const int ok = EVP_DecryptFinal_ex(
            ctx, reinterpret_cast<unsigned char*>(out.data()) + length, &final_length);
        if (ok != 1) {
            throw std::runtime_error{"aes-gcm authentication failed"};
        }
        out.resize(static_cast<std::size_t>(length + final_length));
    } catch (...) {
        EVP_CIPHER_CTX_free(ctx);
        throw;
    }
    EVP_CIPHER_CTX_free(ctx);
    return out;
}

} // namespace ether::store
