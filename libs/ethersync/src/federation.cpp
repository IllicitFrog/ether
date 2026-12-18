#include "ether/sync/federation.hpp"

#include <array>
#include <boost/asio/connect.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/beast/ssl.hpp>
#include <boost/url.hpp>
#include <fcntl.h>
#include <fstream>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <spdlog/spdlog.h>
#include <stdexcept>
#include <unistd.h>
#include <utility>

#include "routes_detail.hpp"
#include <ether/auth/http.hpp>
#include <ether/db/pool.hpp>
#include <ether/http/problem.hpp>
#include <ether/sync/repo.hpp>

namespace ether::fed {

using sync::params;
using sync::query_param;
using sync::request;
using sync::response;

namespace beast = boost::beast;

namespace {

namespace ssl = boost::asio::ssl;
namespace net = boost::asio;
namespace json = boost::json;

constexpr auto kTimestampWindow = std::chrono::seconds{30};
constexpr std::size_t kNonceCacheSize = 4096;
constexpr std::string_view kSigPrefix = "ether-federation-v2";

template <typename... Args> std::vector<std::optional<std::string>> params_of(Args... args) {
    return {std::optional<std::string>{std::string{std::forward<Args>(args)}}...};
}

// ---- small crypto helpers (OpenSSL) ------------------------------------------

std::string b64_encode(const unsigned char* data, std::size_t len) {
    static constexpr char kAlphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((len * 4 + 2) / 3);
    for (std::size_t i = 0; i < len; i += 3) {
        const std::size_t n = std::min<std::size_t>(3, len - i);
        const unsigned triple = static_cast<unsigned>(data[i]) << 16 |
                                (n > 1 ? static_cast<unsigned>(data[i + 1]) : 0u) << 8 |
                                (n > 2 ? static_cast<unsigned>(data[i + 2]) : 0u);
        out += kAlphabet[(triple >> 18) & 0x3f];
        out += kAlphabet[(triple >> 12) & 0x3f];
        out += n > 1 ? kAlphabet[(triple >> 6) & 0x3f] : '=';
        out += n > 2 ? kAlphabet[triple & 0x3f] : '=';
    }
    return out;
}

std::optional<std::vector<unsigned char>> b64_decode(std::string_view text) {
    static constexpr auto kValue = [](char c) -> int {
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
    };
    std::vector<unsigned char> out;
    out.reserve(text.size() * 3 / 4);
    unsigned acc = 0;
    int bits = 0;
    for (const char c : text) {
        if (c == '=' || c == '\n' || c == '\r')
            continue;
        const int v = kValue(c);
        if (v < 0)
            return std::nullopt;
        acc = (acc << 6) | static_cast<unsigned>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<unsigned char>((acc >> bits) & 0xff));
        }
    }
    return out;
}

std::string sha256_hex(std::string_view data) {
    std::array<unsigned char, SHA256_DIGEST_LENGTH> md{};
    SHA256(reinterpret_cast<const unsigned char*>(data.data()), data.size(), md.data());
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(md.size() * 2);
    for (const auto byte : md) {
        out += kHex[byte >> 4];
        out += kHex[byte & 0x0f];
    }
    return out;
}

// Short human-checkable identity, like a host-key fingerprint.
std::string fingerprint_of(const std::string& public_key_b64) {
    const auto raw = b64_decode(public_key_b64);
    std::string hex = raw.has_value()
                          ? sha256_hex({reinterpret_cast<const char*>(raw->data()), raw->size()})
                          : "";
    std::string out;
    for (std::size_t i = 0; i < 16 && i < hex.size(); i += 2) {
        if (!out.empty())
            out += ':';
        out += hex.substr(i, 2);
    }
    return out;
}

std::string random_hex(std::size_t bytes) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::vector<unsigned char> raw(bytes);
    if (RAND_bytes(raw.data(), static_cast<int>(raw.size())) != 1) {
        throw std::runtime_error{"RAND_bytes failed"};
    }
    std::string out;
    out.reserve(bytes * 2);
    for (const auto byte : raw) {
        out += kHex[byte >> 4];
        out += kHex[byte & 0x0f];
    }
    return out;
}

// ed25519 is a one-shot DigestSign/DigestVerify — no digest object involved.
std::optional<std::string> ed25519_sign(std::string_view private_key_pem, std::string_view data) {
    BIO* bio = BIO_new_mem_buf(private_key_pem.data(), static_cast<int>(private_key_pem.size()));
    if (bio == nullptr)
        return std::nullopt;
    EVP_PKEY* key = PEM_read_bio_PrivateKey(bio, nullptr, nullptr, nullptr);
    if (key == nullptr) {
        BIO_free(bio);
        return std::nullopt;
    }
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    std::optional<std::string> out;
    std::size_t len = 0;
    if (ctx != nullptr && EVP_DigestSignInit(ctx, nullptr, nullptr, nullptr, key) == 1 &&
        EVP_DigestSign(ctx, nullptr, &len, reinterpret_cast<const unsigned char*>(data.data()),
                       data.size()) == 1) {
        std::vector<unsigned char> sig(len);
        if (EVP_DigestSign(ctx, sig.data(), &len,
                           reinterpret_cast<const unsigned char*>(data.data()), data.size()) == 1) {
            out = b64_encode(sig.data(), len);
        }
    }
    EVP_MD_CTX_free(ctx);
    EVP_PKEY_free(key);
    BIO_free(bio);
    return out;
}

bool ed25519_verify(std::string_view public_key_b64, std::string_view data,
                    std::string_view signature_b64) {
    const auto raw_key = b64_decode(public_key_b64);
    const auto raw_sig = b64_decode(signature_b64);
    if (!raw_key.has_value() || !raw_sig.has_value()) {
        return false;
    }
    EVP_PKEY* key =
        EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, nullptr, raw_key->data(), raw_key->size());
    if (key == nullptr)
        return false;
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    bool ok = false;
    if (ctx != nullptr && EVP_DigestVerifyInit(ctx, nullptr, nullptr, nullptr, key) == 1) {
        ok =
            EVP_DigestVerify(ctx, raw_sig->data(), raw_sig->size(),
                             reinterpret_cast<const unsigned char*>(data.data()), data.size()) == 1;
    }
    EVP_MD_CTX_free(ctx);
    EVP_PKEY_free(key);
    return ok;
}

std::string signing_string(std::string_view method_or_status, std::string_view target_or_empty,
                           std::string_view body_hash, std::string_view timestamp_or_empty,
                           std::string_view nonce) {
    std::string out{kSigPrefix};
    for (const auto part :
         {method_or_status, target_or_empty, body_hash, timestamp_or_empty, nonce}) {
        out += '\n';
        out += part;
    }
    return out;
}

std::string file_text(const std::string& path) {
    std::ifstream in{path, std::ios::binary};
    if (!in) {
        throw std::runtime_error("cannot read " + path);
    }
    std::string out{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
    return out;
}

} // namespace

// ---- instance ------------------------------------------------------------------

instance::instance(const std::string& storage_root, std::string domain,
                   const std::vector<core::friend_server>& friends)
    : domain_{std::move(domain)} {
    const std::string key_path = storage_root + "/instance.key";
    std::ifstream probe{key_path};
    if (probe) {
        private_key_pem_ = file_text(key_path);
    } else {
        EVP_PKEY* key = EVP_PKEY_Q_keygen(nullptr, nullptr, "ED25519");
        if (key == nullptr) {
            throw std::runtime_error("ed25519 keygen failed");
        }
        // open() with an explicit 0600 mode: the private half must never
        // land world-readable, whatever the umask is.
        const int key_fd = ::open(key_path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        FILE* key_file = key_fd >= 0 ? fdopen(key_fd, "w") : nullptr;
        BIO* bio = key_file != nullptr ? BIO_new_fp(key_file, BIO_NOCLOSE) : nullptr;
        if (bio == nullptr ||
            PEM_write_bio_PrivateKey(bio, key, nullptr, nullptr, 0, nullptr, nullptr) != 1) {
            EVP_PKEY_free(key);
            if (bio != nullptr) {
                BIO_free(bio);
            }
            if (key_file != nullptr) {
                fclose(key_file);
            } else if (key_fd >= 0) {
                ::close(key_fd);
            }
            throw std::runtime_error("cannot write instance key to " + key_path);
        }
        BIO_free(bio);
        fflush(key_file);
        ::fsync(fileno(key_file));
        fclose(key_file);
        // The shareable half lands next to it: this is the file operators
        // copy to the friend, and what [[friends]].keys points at there.
        BIO* pub_bio = BIO_new_file((storage_root + "/instance.pub").c_str(), "w");
        if (pub_bio == nullptr || PEM_write_bio_PUBKEY(pub_bio, key) != 1) {
            EVP_PKEY_free(key);
            if (pub_bio != nullptr)
                BIO_free(pub_bio);
            throw std::runtime_error("cannot write instance public key");
        }
        BIO_free(pub_bio);
        EVP_PKEY_free(key);
        private_key_pem_ = file_text(key_path);
    }

    std::vector<unsigned char> raw(32);
    // Read the raw public key back out of the PEM for the fingerprint.
    BIO* bio = BIO_new_mem_buf(private_key_pem_.data(), static_cast<int>(private_key_pem_.size()));
    EVP_PKEY* key =
        bio != nullptr ? PEM_read_bio_PrivateKey(bio, nullptr, nullptr, nullptr) : nullptr;
    std::size_t len = raw.size();
    if (key == nullptr || EVP_PKEY_get_raw_public_key(key, raw.data(), &len) != 1) {
        EVP_PKEY_free(key);
        BIO_free(bio);
        throw std::runtime_error("cannot read instance public key");
    }
    EVP_PKEY_free(key);
    BIO_free(bio);
    fingerprint_ = fingerprint_of(b64_encode(raw.data(), len));

    for (const auto& friend_ : friends) {
        const std::string pem = file_text(friend_.keys);
        BIO* pem_bio = BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size()));
        EVP_PKEY* pub =
            pem_bio != nullptr ? PEM_read_bio_PUBKEY(pem_bio, nullptr, nullptr, nullptr) : nullptr;
        std::vector<unsigned char> raw_pub(64);
        std::size_t pub_len = raw_pub.size();
        if (pub == nullptr || EVP_PKEY_get_raw_public_key(pub, raw_pub.data(), &pub_len) != 1) {
            EVP_PKEY_free(pub);
            BIO_free(pem_bio);
            throw std::runtime_error("friend key for " + friend_.domain + " (" + friend_.keys +
                                     ") is not a readable public key");
        }
        EVP_PKEY_free(pub);
        BIO_free(pem_bio);
        friend_pin pin{.domain = friend_.domain,
                       .pair = friend_.pair,
                       .public_key_b64 = b64_encode(raw_pub.data(), pub_len),
                       .fingerprint = ""};
        pin.fingerprint = fingerprint_of(pin.public_key_b64);
        friends_.push_back(std::move(pin));
    }
}

const friend_pin* instance::friend_by_domain(std::string_view domain) const {
    for (const auto& friend_ : friends_) {
        if (friend_.domain == domain) {
            return &friend_;
        }
    }
    return nullptr;
}

instance::signed_headers instance::sign_request(std::string_view method, std::string_view target,
                                                std::string_view body,
                                                std::string_view recipient_domain) const {
    const auto timestamp = std::to_string(std::chrono::duration_cast<std::chrono::seconds>(
                                              std::chrono::system_clock::now().time_since_epoch())
                                              .count());
    const auto nonce = random_hex(12);
    // Recipient + sender ride inside the signed data: with only the target
    // signed, a friend could replay a captured request at a third server.
    const std::string data =
        signing_string(method, target, sha256_hex(body), timestamp,
                       nonce + "\n" + std::string{recipient_domain} + "\n" + fingerprint_);
    auto signature = ed25519_sign(private_key_pem_, data);
    if (!signature.has_value()) {
        throw std::runtime_error("ed25519 signing failed");
    }
    return signed_headers{
        .key = fingerprint_, .timestamp = timestamp, .nonce = nonce, .signature = *signature};
}

instance::signed_headers instance::sign_response(unsigned status, std::string_view body,
                                                 std::string_view request_nonce) const {
    const std::string data =
        signing_string(std::to_string(status), "", sha256_hex(body), "", request_nonce);
    auto signature = ed25519_sign(private_key_pem_, data);
    if (!signature.has_value()) {
        throw std::runtime_error("ed25519 signing failed");
    }
    return signed_headers{.key = fingerprint_,
                          .timestamp = "",
                          .nonce = std::string{request_nonce},
                          .signature = *signature};
}

std::optional<friend_pin> instance::verify_request(const http::request& req, std::int64_t now) {
    // Key header carries the SENDER fingerprint; match it to a pinned friend.
    const auto key_header = req["X-Ether-Key"];
    const auto timestamp = req["X-Ether-Timestamp"];
    const auto nonce = req["X-Ether-Nonce"];
    const auto signature = req["X-Ether-Signature"];
    if (key_header.empty() || timestamp.empty() || nonce.empty() || signature.empty()) {
        return std::nullopt;
    }
    const friend_pin* sender = nullptr;
    for (const auto& friend_ : friends_) {
        if (friend_.fingerprint == key_header) {
            sender = &friend_;
        }
    }
    if (sender == nullptr) {
        return std::nullopt;
    }
    std::int64_t then = 0;
    try {
        then = std::stoll(std::string{timestamp});
    } catch (const std::exception&) {
        return std::nullopt;
    }
    // Direct range compare: abs(now - then) overflows on LLONG_MIN.
    if (then < now - kTimestampWindow.count() || then > now + kTimestampWindow.count()) {
        return std::nullopt;
    }
    const std::string nonce_tail = std::string{nonce} + "\n" + domain_ + "\n" + sender->fingerprint;
    const std::string data = signing_string(req.method_string(), req.target(),
                                            sha256_hex(req.body()), timestamp, nonce_tail);
    if (!ed25519_verify(sender->public_key_b64, data, signature)) {
        return std::nullopt;
    }
    // Replay: one nonce per sender inside the timestamp window.
    for (auto& [seen_domain, seen_nonce] : seen_) {
        if (seen_domain == sender->domain && seen_nonce == nonce) {
            return std::nullopt;
        }
    }
    if (seen_.size() < kNonceCacheSize) {
        seen_.emplace_back(sender->domain, nonce);
    } else {
        seen_[seen_cursor_] = {sender->domain, nonce};
        seen_cursor_ = (seen_cursor_ + 1) % kNonceCacheSize;
    }
    return *sender;
}

std::optional<std::string> instance::verify_request(const http::request& req) {
    const auto now = std::chrono::duration_cast<std::chrono::seconds>(
                         std::chrono::system_clock::now().time_since_epoch())
                         .count();
    const auto sender = verify_request(req, now);
    if (!sender.has_value()) {
        return std::nullopt;
    }
    return sender->domain;
}

void instance::sign_response(http::response_base& res, std::string_view request_nonce) {
    const auto headers = sign_response(res.result_int(), res.body(), request_nonce);
    res.set(beast::http::field::server, "etherd");
    res.set("X-Ether-Key", headers.key);
    res.set("X-Ether-Signature", headers.signature);
}

bool instance::verify_response(const http::response_base& res, const friend_pin& friend_,
                               std::string_view request_nonce) const {
    const auto signature = res["X-Ether-Signature"];
    if (signature.empty()) {
        return false;
    }
    const std::string data = signing_string(std::to_string(res.result_int()), "",
                                            sha256_hex(res.body()), "", request_nonce);
    return ed25519_verify(friend_.public_key_b64, data, signature);
}

// ---- replication plumbing (DB side) -------------------------------------------

namespace {

// "bob@b.ca" seen from the b.ca side resolves to the LOCAL bob
// (users.domain = ''); seen from anywhere else it resolves to (or creates)
// a shadow row: no password, no email, never a login. Returns the uuid.
net::awaitable<std::string> resolve_principal(db::pool& pool, std::string_view my_domain,
                                              std::string_view principal,
                                              std::string_view chat_public_key = {}) {
    const auto at = principal.find('@');
    const std::string username{principal.substr(0, at)};
    const std::string domain =
        at == std::string::npos ? std::string{my_domain} : std::string{principal.substr(at + 1)};
    const bool local = domain.empty() || domain == my_domain;
    const std::string lookup_domain = local ? std::string{} : domain;
    auto rows =
        co_await pool.query("SELECT id::text FROM users WHERE username = $1 AND domain = $2",
                            params_of(username, lookup_domain));
    if (!rows.rows.empty()) {
        co_return *rows.rows[0].cells[0];
    }
    if (local) {
        throw http::http_error{http::status::not_found, "Unknown principal",
                               "no local user " + username};
    }
    const auto created = co_await pool.query(
        "INSERT INTO users (username, domain, pass_hash) VALUES ($1, $2, '!fed-shadow') "
        "RETURNING id::text",
        params_of(username, domain));
    const std::string id{*created.rows[0].cells[0]};
    if (!chat_public_key.empty()) {
        co_await pool.query(
            "INSERT INTO chat_identities (user_id, public_key) VALUES ($1::uuid, $2) "
            "ON CONFLICT (user_id) DO NOTHING",
            params_of(id, std::string{chat_public_key}));
    }
    co_return id;
}

std::string principal_part(const json::value& value) {
    return std::string{value.as_string()};
}

// Finds the local row for a federated conversation: a mirror tagged with
// the emitter's domain, or our own home row — whose id IS the origin uuid
// (home rows leave origin_uuid null; the id plays that role). The flag
// matters: home conversations are governed by THIS server, and a friend
// may never mutate their membership or act on our local users in them.
struct conversation_locus {
    std::string id;
    bool home{false};
};
net::awaitable<std::optional<conversation_locus>>
conversation_by_origin(db::pool& pool, std::string_view emitter_domain,
                       std::string_view origin_uuid) {
    auto rows =
        co_await pool.query("SELECT id::text, (origin_domain = '')::int FROM conversations WHERE "
                            "(origin_domain = $2 AND origin_uuid = $1::uuid) OR "
                            "(origin_domain = '' AND id = $1::uuid) LIMIT 1",
                            params_of(std::string{origin_uuid}, std::string{emitter_domain}));
    if (rows.rows.empty()) {
        co_return std::nullopt;
    }
    co_return conversation_locus{std::string{*rows.rows[0].cells[0]},
                                 *rows.rows[0].cells[1] == "1"};
}

// "bob" and "bob@<my domain>" name a LOCAL user. A friend may only speak
// about its own users inside our home conversations, so require the
// explicit @<emitter> form there.
bool principal_on_domain(const std::string& principal, std::string_view domain) {
    const auto at = principal.rfind('@');
    return at != std::string::npos && principal.substr(at + 1) == domain;
}

net::awaitable<bool> is_member(db::pool& pool, const std::string& conversation_id,
                               const std::string& user_id) {
    auto rows = co_await pool.query(
        "SELECT 1 FROM conversation_members WHERE conversation_id = $1::uuid AND "
        "user_id = $2::uuid LIMIT 1",
        params_of(conversation_id, user_id));
    co_return !rows.rows.empty();
}

// Installs (or repairs) a replicated key bag. wrapped_by is the principal
// that actually sealed it — writing the recipient here would make the SPA
// unwrap against the wrong public key and lock the member out. The wrapper's
// public key is snapshotted so unwrapping survives their departure or account
// loss. Eras ride along; an emitter that predates them lands on era 0.
net::awaitable<void> install_bag(db::pool& pool, const std::string& local_id,
                                 const std::string& user_id, const std::string& wrapped_by,
                                 const json::object& bag) {
    const int generation = bag.contains("generation") && bag.at("generation").is_number()
                               ? static_cast<int>(bag.at("generation").as_int64())
                               : 0;
    auto key_rows = co_await pool.query(
        "SELECT COALESCE(public_key, '') FROM chat_identities WHERE user_id = $1::uuid",
        params_of(wrapped_by));
    const std::string wrapper_key = key_rows.rows.empty() || !key_rows.rows[0].cells[0].has_value()
                                        ? ""
                                        : *key_rows.rows[0].cells[0];
    co_await pool.query(
        "INSERT INTO conversation_keys (conversation_id, user_id, wrapped_by, wrapped_by_key, "
        "blob, iv, generation) "
        "VALUES ($1::uuid, $2::uuid, $3::uuid, $4, $5, $6, $7) "
        "ON CONFLICT (conversation_id, user_id, generation) DO UPDATE SET wrapped_by = $3::uuid, "
        "wrapped_by_key = $4, blob = $5, iv = $6",
        params_of(local_id, user_id, wrapped_by, wrapper_key,
                  std::string{bag.at("blob").as_string()}, std::string{bag.at("iv").as_string()},
                  std::to_string(generation)));
}

} // namespace

net::awaitable<void> outbox_append(db::pool& pool, std::string_view domain, std::string_view kind,
                                   const http::json::value& payload) {
    co_await pool.query(
        "INSERT INTO federation_outbox (domain, kind, payload) VALUES ($1, $2, $3)",
        params_of(std::string{domain}, std::string{kind}, json::serialize(payload)));
}

net::awaitable<void> apply_events(db::pool& pool, std::string_view my_domain,
                                  std::string_view emitter_domain,
                                  const http::json::value& events_value) {
    if (!events_value.is_array()) {
        throw http::http_error{http::status::bad_request, "Invalid request",
                               "events must be an array"};
    }
    for (const auto& event_value : events_value.as_array()) {
        std::string kind;
        try {
            const json::object& event = event_value.as_object();
            kind = std::string{event.at("kind").as_string()};
            const json::object& payload = event.at("payload").as_object();

            if (kind == "conversation") {
                // The emitter homed a conversation; mirror it. Members arrive
                // with their wrapped key bags so each side installs its locals'.
                const std::string origin{principal_part(payload.at("origin_uuid"))};
                const auto existing = co_await conversation_by_origin(pool, emitter_domain, origin);
                if (existing.has_value()) {
                    continue;
                }
                // The mirror keeps the home's uuid as its own id: the SPA salts
                // the key wrap and message AAD with the conversation id, so a
                // fresh local id would break every unwrap on this side.
                co_await pool.query(
                    "INSERT INTO conversations (id, kind, title, origin_domain, origin_uuid) "
                    "VALUES ($1::uuid, $2, $3, $4, $1::uuid)",
                    params_of(origin, std::string{payload.at("kind").as_string()},
                              std::string{payload.at("title").as_string()},
                              std::string{emitter_domain}));
                const std::string local_id{origin};
                for (const auto& member_value : payload.at("members").as_array()) {
                    const json::object& member = member_value.as_object();
                    const std::string member_key =
                        member.contains("public_key")
                            ? std::string{member.at("public_key").as_string()}
                            : std::string{};
                    const std::string user_id = co_await resolve_principal(
                        pool, my_domain, principal_part(member.at("principal")), member_key);
                    co_await pool.query(
                        "INSERT INTO conversation_members (conversation_id, user_id) "
                        "VALUES ($1::uuid, $2::uuid) ON CONFLICT DO NOTHING",
                        params_of(local_id, user_id));
                    if (auto* wrapped = member.if_contains("wrapped");
                        wrapped != nullptr && wrapped->is_object()) {
                        const json::object& bag = wrapped->as_object();
                        const std::string wrapper =
                            bag.contains("wrapped_by")
                                ? co_await resolve_principal(pool, my_domain,
                                                             principal_part(bag.at("wrapped_by")))
                                : user_id;
                        co_await install_bag(pool, local_id, user_id, wrapper, bag);
                    }
                }
            } else if (kind == "membership") {
                const std::string origin{principal_part(payload.at("origin_uuid"))};
                const auto locus = co_await conversation_by_origin(pool, emitter_domain, origin);
                if (!locus.has_value()) {
                    continue;
                }
                const std::string principal = principal_part(payload.at("principal"));
                if (locus->home) {
                    // The home owns membership: a friend may neither remove
                    // members nor add principals in our own conversations.
                    if (payload.at("action") == "remove") {
                        spdlog::warn(
                            "federation: ignored membership remove on home conversation {}",
                            locus->id);
                        continue;
                    }
                    if (!principal_on_domain(principal, emitter_domain)) {
                        spdlog::warn(
                            "federation: ignored non-friend principal on home conversation");
                        continue;
                    }
                }
                const std::string user_id = co_await resolve_principal(pool, my_domain, principal);
                if (payload.at("action") == "remove") {
                    // The leaver's wraps go with them, mirroring the home side.
                    co_await pool.query(
                        "DELETE FROM conversation_members WHERE conversation_id = $1::uuid AND "
                        "user_id = $2::uuid",
                        params_of(locus->id, user_id));
                    co_await pool.query(
                        "DELETE FROM conversation_keys WHERE conversation_id = $1::uuid AND "
                        "user_id = $2::uuid",
                        params_of(locus->id, user_id));
                    continue;
                }
                if (locus->home && !(co_await is_member(pool, locus->id, user_id))) {
                    spdlog::warn("federation: ignored membership add for non-member on home "
                                 "conversation");
                    continue;
                }
                co_await pool.query("INSERT INTO conversation_members (conversation_id, user_id) "
                                    "VALUES ($1::uuid, $2::uuid) ON CONFLICT DO NOTHING",
                                    params_of(locus->id, user_id));
                if (auto* wrapped = payload.if_contains("wrapped");
                    wrapped != nullptr && wrapped->is_object() &&
                    (co_await is_member(pool, locus->id, user_id))) {
                    const json::object& bag = wrapped->as_object();
                    const int generation =
                        bag.contains("generation") && bag.at("generation").is_number()
                            ? static_cast<int>(bag.at("generation").as_int64())
                            : 0;
                    // A replace event is the home's hard cut: eras below the
                    // new one are gone here too, or this server would keep
                    // decrypting messages the home has already sealed away.
                    if (payload.contains("mode") && payload.at("mode").is_string() &&
                        payload.at("mode").as_string() == "replace") {
                        co_await pool.query(
                            "DELETE FROM conversation_keys WHERE conversation_id = $1::uuid "
                            "AND generation < $2",
                            params_of(locus->id, std::to_string(generation)));
                    }
                    const std::string wrapper = co_await resolve_principal(
                        pool, my_domain, principal_part(bag.at("wrapped_by")));
                    co_await install_bag(pool, locus->id, user_id, wrapper, bag);
                }
            } else if (kind == "message") {
                const std::string origin{principal_part(payload.at("origin_uuid"))};
                const auto locus = co_await conversation_by_origin(pool, emitter_domain, origin);
                if (!locus.has_value()) {
                    continue;
                }
                const std::string sender_principal = principal_part(payload.at("sender"));
                if (locus->home && !principal_on_domain(sender_principal, emitter_domain)) {
                    spdlog::warn("federation: ignored message from non-friend sender on home "
                                 "conversation");
                    continue;
                }
                const std::string sender =
                    co_await resolve_principal(pool, my_domain, sender_principal);
                const int key_generation =
                    payload.contains("key_generation") && payload.at("key_generation").is_number()
                        ? static_cast<int>(payload.at("key_generation").as_int64())
                        : 0;
                const auto inserted = co_await pool.query(
                    "INSERT INTO messages (id, conversation_id, sender_id, body, iv, created_at, "
                    "key_generation) "
                    "VALUES ($1::uuid, $2::uuid, $3::uuid, $4, $5, $6::timestamptz, $7) "
                    "ON CONFLICT (id) DO NOTHING RETURNING id::text",
                    params_of(principal_part(payload.at("uuid")), locus->id, sender,
                              std::string{payload.at("body").as_string()},
                              std::string{payload.at("iv").as_string()},
                              std::string{payload.at("created_at").as_string()},
                              std::to_string(key_generation)));
                // Unread badges for LOCAL members, only when the message was
                // actually new: redelivery (at-least-once, crash between apply
                // and cursor persist) must not duplicate notifications.
                if (inserted.rows.empty()) {
                    continue;
                }
                const auto members =
                    co_await pool.query("SELECT u.id::text FROM conversation_members m JOIN users "
                                        "u ON u.id = m.user_id "
                                        "WHERE m.conversation_id = $1::uuid AND u.id <> $2::uuid "
                                        "AND (u.domain = '' OR u.domain = $3)",
                                        params_of(locus->id, sender, std::string{my_domain}));
                for (const auto& row : members.rows) {
                    co_await pool.query(
                        // Chat notifications follow the recipient's chat_notify.
                        "INSERT INTO notifications (user_id, kind, title, body, link) "
                        "SELECT $1::uuid, 'message', $2, $3, '' "
                        "WHERE EXISTS (SELECT 1 FROM users WHERE id = $1::uuid AND chat_notify)",
                        params_of(*row.cells[0], std::string{payload.at("title").as_string()},
                                  std::string{payload.at("preview").as_string()}));
                }
            } else if (kind == "receipt") {
                const std::string origin{principal_part(payload.at("origin_uuid"))};
                const auto locus = co_await conversation_by_origin(pool, emitter_domain, origin);
                if (!locus.has_value()) {
                    continue;
                }
                const std::string principal = principal_part(payload.at("principal"));
                if (locus->home && !principal_on_domain(principal, emitter_domain)) {
                    spdlog::warn("federation: ignored receipt for non-friend principal on home "
                                 "conversation");
                    continue;
                }
                const std::string user_id = co_await resolve_principal(pool, my_domain, principal);
                co_await pool.query(
                    "UPDATE conversation_members SET last_read_at = $3::timestamptz "
                    "WHERE conversation_id = $1::uuid AND user_id = $2::uuid",
                    params_of(locus->id, user_id,
                              std::string{payload.at("last_read_at").as_string()}));
            } else if (kind == "notification") {
                const std::string target_principal = principal_part(payload.at("for"));
                if (!principal_on_domain(target_principal, emitter_domain)) {
                    // Inbound-only kind: without the domain pin, a friend could
                    // target any LOCAL user by bare name.
                    spdlog::warn("federation: ignored notification for non-friend principal");
                    continue;
                }
                const std::string user_id =
                    co_await resolve_principal(pool, my_domain, target_principal);
                co_await pool.query(
                    // A remote 'message' still honors the local chat_notify flag.
                    "INSERT INTO notifications (id, user_id, kind, title, body, link, created_at) "
                    "SELECT $1::uuid, $2::uuid, $3, $4, $5, $6, $7::timestamptz "
                    "WHERE ($3 <> 'message' OR EXISTS (SELECT 1 FROM users "
                    "WHERE id = $2::uuid AND chat_notify)) "
                    "ON CONFLICT (id) DO NOTHING",
                    params_of(principal_part(payload.at("uuid")), user_id,
                              std::string{payload.at("kind").as_string()},
                              std::string{payload.at("title").as_string()},
                              std::string{payload.at("body").as_string()},
                              std::string{payload.at("link").as_string()},
                              std::string{payload.at("created_at").as_string()}));
            } else if (kind == "notification-read") {
                // Read on the mirror side; the home's shadow copy follows.
                co_await pool.query("UPDATE notifications SET read_at = now() WHERE id = $1::uuid "
                                    "AND read_at IS NULL",
                                    params_of(principal_part(payload.at("uuid"))));
            }
        } catch (const std::exception& err) {
            // One malformed or stale event must not halt replication for the
            // pair forever: log, skip, and let the cursor advance.
            spdlog::warn("federation: skipped event ({}): {}", kind, err.what());
        }
        // Unknown kinds are ignored: forward compatibility between versions.
    }
}

// ---- endpoints -----------------------------------------------------------------

void wire_federation_routes(http::router& routes, db::pool& pool, instance& fed) {
    // Handshake: identity probe for the admin "verify now" button and the
    // client loop's reachability check.
    routes.add(http::verb::get, "/federation/v1/ping",
               [&fed](const request&, const params&) -> http::net::awaitable<response> {
                   co_return http::make_json(
                       http::status::ok, http::json::object{{"domain", fed.domain()},
                                                            {"fingerprint", fed.fingerprint()}});
               });

    // Directory listing: usernames of our local users who hold a chat
    // identity, so the friend's picker can offer them. Public data.
    routes.add(http::verb::get, "/federation/v1/directory",
               [&pool](const request&, const params&) -> http::net::awaitable<response> {
                   auto rows = co_await pool.query(
                       "SELECT u.username FROM users u JOIN chat_identities i ON "
                       "i.user_id = u.id WHERE u.domain = '' AND NOT u.disabled AND "
                       "u.deleted_at IS NULL AND i.public_key <> '' ORDER BY u.username");
                   json::array users;
                   for (const auto& row : rows.rows) {
                       users.push_back(json::string(*row.cells[0]));
                   }
                   co_return http::make_json(http::status::ok,
                                             json::object{{"users", std::move(users)}});
               });

    // Directory lookup: the chat public key of one of OUR local users, so
    // the friend can wrap a conversation key for them. Public data.
    routes.add(
        http::verb::get, "/federation/v1/directory/{username}",
        [&pool, &fed](const request&, const params& p) -> http::net::awaitable<response> {
            auto rows = co_await pool.query(
                "SELECT i.public_key FROM chat_identities i JOIN users u ON u.id = i.user_id "
                "WHERE u.username = $1 AND u.domain = ''",
                params_of(std::string{p.at("username")}));
            if (rows.rows.empty() || rows.rows[0].cells[0]->empty()) {
                throw http::http_error{http::status::not_found, "Unknown user",
                                       "no chat identity for " + std::string{p.at("username")} +
                                           "@" + fed.domain()};
            }
            co_return http::make_json(http::status::ok,
                                      http::json::object{{"username", p.at("username")},
                                                         {"domain", fed.domain()},
                                                         {"public_key", *rows.rows[0].cells[0]}});
        });

    // The friend pulls OUR outbox for ITS domain; rows actually returned
    // (and only those) are pruned. Filtering by the verified sender is what
    // makes this a per-friend queue — unfiltered, a hub's spokes would read
    // each other's events and delete rows their peers never received.
    routes.add(
        http::verb::get, "/federation/v1/updates",
        [&pool](const request& req, const params&) -> http::net::awaitable<response> {
            const std::string sender{req["X-Ether-Verified-Domain"]};
            if (sender.empty()) {
                throw http::http_error{http::status::forbidden, "Unknown sender",
                                       "no verified friend on this connection"};
            }
            std::int64_t after = 0;
            try {
                after =
                    std::stoll(std::string{ether::sync::query_param(req, "after").value_or("0")});
            } catch (const std::exception&) {
                throw http::http_error{http::status::bad_request, "Invalid cursor",
                                       "after must be an integer"};
            }
            auto rows =
                co_await pool.query("SELECT seq::text, kind, payload FROM federation_outbox "
                                    "WHERE domain = $2 AND seq > $1 ORDER BY seq LIMIT 200",
                                    params_of(std::to_string(after), sender));
            http::json::array events;
            std::int64_t next = after;
            for (const auto& row : rows.rows) {
                const std::int64_t seq = std::stoll(*row.cells[0]);
                next = std::max(next, seq);
                events.push_back(http::json::object{{"kind", *row.cells[1]},
                                                    {"payload", http::json::parse(*row.cells[2])}});
            }
            // Prune through the highest sequence ACTUALLY RETURNED — a caller
            // cannot drop rows it has not been handed.
            if (next > after) {
                co_await pool.query("DELETE FROM federation_outbox WHERE domain = $2 AND seq <= $1",
                                    params_of(std::to_string(next), sender));
            }
            co_return http::make_json(
                http::status::ok,
                http::json::object{{"events", events}, {"next_cursor", std::to_string(next)}});
        });

    // The friend pushes its outbox events (mirror-side sends, receipts,
    // notification reads). Applied symmetrically by the same applier.
    routes.add(http::verb::post, "/federation/v1/ingest",
               [&pool, &fed](const request& req, const params&) -> http::net::awaitable<response> {
                   const auto body = http::require_object(req);
                   // server.cpp verified the signature and stamped the
                   // verified sender domain — a client-supplied header never
                   // names the emitter (set() overwrites anything sent).
                   const std::string domain{req["X-Ether-Verified-Domain"]};
                   const friend_pin* emitter = fed.friend_by_domain(domain);
                   if (emitter == nullptr) {
                       throw http::http_error{http::status::forbidden, "Unknown sender",
                                              "key is not a pinned friend"};
                   }
                   co_await apply_events(pool, fed.domain(), emitter->domain, body.at("events"));
                   co_return http::make_json(http::status::ok, http::json::object{{"ok", true}});
               });
}

// Admin view: what is pinned per friend, and how fresh the last exchange was.
void wire_friend_status(http::router& routes, db::pool& pool, const instance& fed) {
    routes.add(http::verb::get, "/api/v1/admin/friends",
               [&pool, &fed](const request& req, const params&) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   if (actor.role != "admin") {
                       throw http::http_error{http::status::forbidden, "Forbidden", "admin only"};
                   }
                   http::json::array friends;
                   for (const auto& friend_ : fed.friends()) {
                       http::json::object row{{"domain", friend_.domain},
                                              {"pair", friend_.pair},
                                              {"fingerprint", friend_.fingerprint}};
                       friends.push_back(std::move(row));
                   }
                   co_return http::make_json(http::status::ok,
                                             http::json::object{{"domain", fed.domain()},
                                                                {"fingerprint", fed.fingerprint()},
                                                                {"friends", std::move(friends)}});
               });
}

// ---- signed client --------------------------------------------------------------

net::awaitable<http::json::value> call(const net::any_io_executor& ex, const instance& fed,
                                       const friend_pin& friend_, std::string_view method,
                                       std::string_view target, const http::json::value& body) {
    using tcp = net::ip::tcp;
    const std::string body_text =
        body.kind() == http::json::kind::null ? "" : json::serialize(body);
    const auto headers = fed.sign_request(method, target, body_text, friend_.domain);

    // Keep the URL string alive: parse_uri's view references it, so building
    // the address inline would leave host()/port() dangling mid-call.
    const std::string dial_url = "https://" + friend_.domain + std::string{target};
    const auto parsed = boost::urls::parse_uri(dial_url);
    if (!parsed.has_value()) {
        throw http::http_error{http::status::bad_gateway, "Bad friend address", friend_.domain};
    }
    std::string host{parsed->host()};
    const std::string service{parsed->port_number() != 0 ? std::to_string(parsed->port_number())
                                                         : "443"};
    ssl::context tls{ssl::context::tls_client};
    // Opportunistic: the pinned ed25519 signature is the identity, so no CA
    // ceremony — exactly the SSH model for closed friend pairs.
    tls.set_verify_mode(ssl::verify_none);

    tcp::resolver resolver{ex};
    ssl::stream<beast::tcp_stream> stream{beast::tcp_stream{ex}, tls};
    const auto endpoints = co_await resolver.async_resolve(host, service, net::use_awaitable);
    beast::get_lowest_layer(stream).expires_after(std::chrono::seconds{10});
    co_await beast::get_lowest_layer(stream).async_connect(endpoints, net::use_awaitable);
    // The OpenSSL macro's C-style cast fires gcc -Wold-style-cast at the use site.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wold-style-cast"
    if (!SSL_set_tlsext_host_name(stream.native_handle(), host.c_str())) {
        throw http::http_error{http::status::bad_gateway, "SNI failed", host};
    }
#pragma GCC diagnostic pop
    co_await stream.async_handshake(ssl::stream_base::client, net::use_awaitable);

    beast::http::request<beast::http::string_body> req{beast::http::string_to_verb(method),
                                                       std::string{target}, 11};
    req.set(beast::http::field::host, host);
    req.set(beast::http::field::content_type, "application/json");
    req.set("X-Ether-Key", headers.key);
    req.set("X-Ether-Timestamp", headers.timestamp);
    req.set("X-Ether-Nonce", headers.nonce);
    req.set("X-Ether-Signature", headers.signature);
    req.body() = body_text;
    req.prepare_payload();
    co_await beast::http::async_write(stream, req);

    beast::flat_buffer buffer;
    beast::http::response_parser<beast::http::string_body> parser;
    parser.body_limit(16 * 1024 * 1024);
    co_await beast::http::async_read(stream, buffer, parser);
    beast::http::response<beast::http::string_body> res = parser.release();
    if (!fed.verify_response(res, friend_, headers.nonce)) {
        throw http::http_error{http::status::bad_gateway, "Friend response failed verification",
                               friend_.domain};
    }
    if (res.result_int() >= 400) {
        throw http::http_error{http::status::bad_gateway, "Friend rejected the request",
                               friend_.domain};
    }
    if (res.body().empty()) {
        co_return http::json::value{};
    }
    co_return http::json::parse(res.body());
}

// ---- client role ----------------------------------------------------------------

net::awaitable<void> client_loop(net::io_context& io, instance& fed, db::pool& pool,
                                 std::shared_ptr<net::steady_timer> clock) {
    auto backoff = std::chrono::seconds{3};
    for (;;) {
        clock->expires_after(backoff);
        boost::system::error_code wait_ec;
        co_await clock->async_wait(net::redirect_error(net::use_awaitable, wait_ec));
        if (wait_ec == net::error::operation_aborted) {
            co_return; // shutdown: the caller cancelled the clock
        }
        bool ok = true;
        for (const auto& friend_ : fed.friends()) {
            if (friend_.pair != "client") {
                continue; // server role: the friend dials us
            }
            try {
                // 1. Push everything my outbox has not delivered yet.
                auto state = co_await pool.query(
                    "SELECT pull_cursor::text, push_cursor::text FROM federation_state "
                    "WHERE domain = $1",
                    params_of(friend_.domain));
                std::int64_t pull_cursor = 0;
                std::int64_t push_cursor = 0;
                if (!state.rows.empty()) {
                    pull_cursor = std::stoll(*state.rows[0].cells[0]);
                    push_cursor = std::stoll(*state.rows[0].cells[1]);
                }
                auto pending =
                    co_await pool.query("SELECT seq::text, kind, payload FROM federation_outbox "
                                        "WHERE domain = $1 AND seq > $2 ORDER BY seq LIMIT 200",
                                        params_of(friend_.domain, std::to_string(push_cursor)));
                if (!pending.rows.empty()) {
                    http::json::array events;
                    std::int64_t highest = push_cursor;
                    for (const auto& row : pending.rows) {
                        const std::int64_t seq = std::stoll(*row.cells[0]);
                        highest = std::max(highest, seq);
                        events.push_back(
                            http::json::object{{"kind", *row.cells[1]},
                                               {"payload", http::json::parse(*row.cells[2])}});
                    }
                    co_await call(io.get_executor(), fed, friend_, "POST", "/federation/v1/ingest",
                                  http::json::object{{"events", std::move(events)}});
                    push_cursor = highest;
                }
                // Ingest applied them durably; a server-pair friend never
                // pulls our outbox, so prune delivered rows here every tick.
                co_await pool.query("DELETE FROM federation_outbox WHERE domain = $1 AND seq <= $2",
                                    params_of(friend_.domain, std::to_string(push_cursor)));
                // 2. Pull the friend's outbox and apply it here.
                const auto updates =
                    co_await call(io.get_executor(), fed, friend_, "GET",
                                  "/federation/v1/updates?after=" + std::to_string(pull_cursor));
                const auto& updates_obj = updates.as_object();
                const std::int64_t next_cursor =
                    std::stoll(std::string{updates_obj.at("next_cursor").as_string()});
                const auto& events = updates_obj.at("events");
                if (!events.as_array().empty()) {
                    co_await apply_events(pool, fed.domain(), friend_.domain, events);
                }
                // 3. Persist cursors + liveness.
                co_await pool.query(
                    "INSERT INTO federation_state (domain, pull_cursor, push_cursor, "
                    "last_contact, updated_at) VALUES ($1, $2, $3, now(), now()) "
                    "ON CONFLICT (domain) DO UPDATE SET pull_cursor = $2, push_cursor = $3, "
                    "last_contact = now(), updated_at = now()",
                    params_of(friend_.domain, std::to_string(next_cursor),
                              std::to_string(push_cursor)));
            } catch (const std::exception& err) {
                // Friend down or wire flaky: back off, log it, and keep the
                // remaining friends ticking — one dead pair must not starve
                // every other pair in silence.
                ok = false;
                spdlog::warn("federation: {} failed: {}", friend_.domain, err.what());
                continue;
            }
        }
        backoff = ok ? std::chrono::seconds{3} : std::min(backoff * 2, std::chrono::seconds{30});
    }
}

} // namespace ether::fed
