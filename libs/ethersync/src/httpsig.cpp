#include <ether/sync/httpsig.hpp>

#include <array>
#include <span>
#include <stdexcept>
#include <vector>

#include <openssl/bio.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>
#include <openssl/sha.h>

namespace ether::sync::httpsig {
namespace {

// The RSA keygen knobs are OpenSSL macros with C-style casts; silence the
// warning they trip under the strict warning set (same pattern as the client's
// SSL_set_tlsext_host_name call).
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wold-style-cast"

std::string base64_encode(std::span<const unsigned char> bytes) {
    // 4 out-chars per 3 in-bytes, rounded up, plus padding.
    std::string out((bytes.size() + 2) / 3 * 4, '\0');
    const int written = EVP_EncodeBlock(reinterpret_cast<unsigned char*>(out.data()), bytes.data(),
                                        static_cast<int>(bytes.size()));
    out.resize(static_cast<std::size_t>(written));
    return out;
}

std::vector<unsigned char> base64_decode(std::string_view text) {
    std::vector<unsigned char> out(text.size() / 4 * 3 + 3, 0);
    const int written =
        EVP_DecodeBlock(out.data(), reinterpret_cast<const unsigned char*>(text.data()),
                        static_cast<int>(text.size()));
    if (written < 0) {
        throw std::runtime_error{"httpsig: bad base64"};
    }
    // EVP_DecodeBlock ignores padding; strip the bytes it counted without it.
    std::size_t padding = 0;
    while (padding < text.size() && text[text.size() - 1 - padding] == '=') {
        ++padding;
    }
    out.resize(static_cast<std::size_t>(written) - padding);
    return out;
}

std::string bio_to_string(BIO* bio) {
    char* data = nullptr;
    const long len = BIO_get_mem_data(bio, &data);
    return std::string{data, static_cast<std::size_t>(len)};
}

// Signs the canonical signing string and returns the base64 signature.
std::string sign_string(const std::string& signing_string, EVP_PKEY* key) {
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    if (ctx == nullptr) {
        throw std::runtime_error{"httpsig: EVP_MD_CTX_new failed"};
    }
    std::array<unsigned char, 512> sig{};
    std::size_t sig_len = sizeof(sig);
    const bool ok = EVP_DigestSignInit(ctx, nullptr, EVP_sha256(), nullptr, key) == 1 &&
                    EVP_DigestSign(ctx, sig.data(), &sig_len,
                                   reinterpret_cast<const unsigned char*>(signing_string.data()),
                                   signing_string.size()) == 1;
    EVP_MD_CTX_free(ctx);
    if (!ok) {
        throw std::runtime_error{"httpsig: RSA-SHA256 signing failed"};
    }
    return base64_encode({sig.data(), sig_len});
}

// Reads one quoted value out of a Signature header fragment ("signature=\"...\"").
std::string_view header_param(std::string_view header, std::string_view name) {
    const std::string needle = std::string{name} + "=\"";
    const auto start = header.find(needle);
    if (start == std::string_view::npos) {
        return {};
    }
    const auto value_start = start + needle.size();
    const auto end = header.find('"', value_start);
    if (end == std::string_view::npos) {
        return {};
    }
    return header.substr(value_start, end - value_start);
}

#pragma GCC diagnostic pop

} // namespace

actor_keys generate_actor_keypair() {
    EVP_PKEY_CTX* ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr);
    if (ctx == nullptr) {
        throw std::runtime_error{"httpsig: keygen context failed"};
    }
    EVP_PKEY* pkey = nullptr;
    const bool generated = EVP_PKEY_keygen_init(ctx) == 1 &&
                           EVP_PKEY_CTX_set_rsa_keygen_bits(ctx, 2048) == 1 &&
                           EVP_PKEY_keygen(ctx, &pkey) == 1;
    EVP_PKEY_CTX_free(ctx);
    if (!generated) {
        throw std::runtime_error{"httpsig: RSA-2048 keygen failed"};
    }

    BIO* priv = BIO_new(BIO_s_mem());
    BIO* pub = BIO_new(BIO_s_mem());
    const bool pem_ok =
        priv != nullptr && pub != nullptr &&
        PEM_write_bio_PrivateKey(priv, pkey, nullptr, nullptr, 0, nullptr, nullptr) == 1 &&
        PEM_write_bio_PUBKEY(pub, pkey) == 1;
    actor_keys keys;
    if (pem_ok) {
        keys.private_pem = bio_to_string(priv);
        keys.public_pem = bio_to_string(pub);
    }
    BIO_free_all(priv);
    BIO_free_all(pub);
    EVP_PKEY_free(pkey);
    if (!pem_ok) {
        throw std::runtime_error{"httpsig: PEM encoding failed"};
    }
    return keys;
}

std::string digest_header(std::string_view body) {
    std::array<unsigned char, SHA256_DIGEST_LENGTH> md{};
    SHA256(reinterpret_cast<const unsigned char*>(body.data()), body.size(), md.data());
    return "SHA-256=" + base64_encode(md);
}

std::string sign_request(std::string_view method, std::string_view path_with_query,
                         std::string_view host, std::string_view date,
                         std::string_view digest_base64, std::string_view key_id,
                         std::string_view private_key_pem) {
    BIO* bio = BIO_new_mem_buf(private_key_pem.data(), static_cast<int>(private_key_pem.size()));
    if (bio == nullptr) {
        throw std::runtime_error{"httpsig: key bio failed"};
    }
    EVP_PKEY* key = PEM_read_bio_PrivateKey(bio, nullptr, nullptr, nullptr);
    BIO_free_all(bio);
    if (key == nullptr) {
        throw std::runtime_error{"httpsig: unreadable private key"};
    }
    const std::string signing_string =
        "(request-target): " + std::string{method} + " " + std::string{path_with_query} +
        "\nhost: " + std::string{host} + "\ndate: " + std::string{date} +
        "\ndigest: " + std::string{digest_base64};
    try {
        const std::string b64 = sign_string(signing_string, key);
        EVP_PKEY_free(key);
        return "keyId=\"" + std::string{key_id} +
               "\",algorithm=\"rsa-sha256\",headers=\"(request-target) host date digest\","
               "signature=\"" +
               b64 + "\"";
    } catch (...) {
        EVP_PKEY_free(key);
        throw;
    }
}

bool verify_request(std::string_view signature_header, std::string_view method,
                    std::string_view path_with_query, std::string_view host, std::string_view date,
                    std::string_view digest_header_value, std::string_view body,
                    std::string_view public_key_pem) {
    // Body integrity first: the request's Digest header must match the bytes
    // that actually arrived — independent of the signature check below.
    if (digest_header_value != digest_header(body)) {
        return false;
    }
    const auto signature_b64 = header_param(signature_header, "signature");
    if (signature_b64.empty()) {
        return false;
    }
    const auto headers = header_param(signature_header, "headers");
    if (headers.find("digest") == std::string_view::npos) {
        return false; // body integrity is part of the deal, not optional
    }

    BIO* bio = BIO_new_mem_buf(public_key_pem.data(), static_cast<int>(public_key_pem.size()));
    if (bio == nullptr) {
        return false;
    }
    EVP_PKEY* key = PEM_read_bio_PUBKEY(bio, nullptr, nullptr, nullptr);
    BIO_free_all(bio);
    if (key == nullptr) {
        return false;
    }
    std::string signing_string =
        "(request-target): " + std::string{method} + " " + std::string{path_with_query};
    // Rebuild the signing string in the sender's declared header order, with
    // the values exactly as they arrived on the wire.
    std::size_t start = 0;
    while (start < headers.size()) {
        const auto comma = headers.find(' ', start);
        const std::string_view part = headers.substr(
            start, comma == std::string_view::npos ? std::string_view::npos : comma - start);
        if (!part.empty() && part != "(request-target)") {
            signing_string += "\n" + std::string{part} + ": ";
            if (part == "host") {
                signing_string += host;
            } else if (part == "date") {
                signing_string += date;
            } else if (part == "digest") {
                signing_string += digest_header_value;
            } else {
                signing_string += "?"; // unknown header: never matches a sane sender
            }
        }
        if (comma == std::string_view::npos) {
            break;
        }
        start = comma + 1;
    }
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    if (ctx == nullptr) {
        EVP_PKEY_free(key);
        return false;
    }
    auto sig_bytes = base64_decode(signature_b64);
    const bool ok = EVP_DigestVerifyInit(ctx, nullptr, EVP_sha256(), nullptr, key) == 1 &&
                    EVP_DigestVerify(ctx, sig_bytes.data(), sig_bytes.size(),
                                     reinterpret_cast<const unsigned char*>(signing_string.data()),
                                     signing_string.size()) == 1;
    EVP_MD_CTX_free(ctx);
    EVP_PKEY_free(key);
    return ok;
}

} // namespace ether::sync::httpsig
