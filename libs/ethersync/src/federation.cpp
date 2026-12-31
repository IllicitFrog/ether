#include "ether/sync/federation.hpp"
#include "repo_shared.hpp"

#include <algorithm>
#include <array>
#include <boost/asio/connect.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/beast/ssl.hpp>
#include <boost/url.hpp>
#include <fcntl.h>
#include <fstream>
#include <map>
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
#include <ether/auth/sessions.hpp>
#include <ether/db/pool.hpp>
#include <ether/http/problem.hpp>
#include <ether/http/rate_limit.hpp>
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
namespace sync = ether::sync;

constexpr auto kTimestampWindow = std::chrono::seconds{30};
constexpr std::size_t kNoncePerPeer = 4096;
// Fake domains must not grow the replay map forever: cap tracked peers and
// evict the peer with the smallest ring before admitting a new domain.
constexpr std::size_t kMaxTrackedPeers = 256;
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

instance::instance(from_pins_t, const std::string& storage_root, std::string domain,
                   std::vector<friend_pin> peers)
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
        // The shareable half lands next to it: operators copy this file
        // when they want to eyeball the key a fingerprint stands for.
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
    public_key_b64_ = b64_encode(raw.data(), len);
    fingerprint_ = peer_fingerprint(public_key_b64_);

    for (auto& pin : peers) {
        pin.fingerprint = peer_fingerprint(pin.public_key_b64);
        friends_.push_back(pin);
    }
}

std::optional<friend_pin> instance::friend_by_domain(std::string_view domain) const {
    std::lock_guard lock(peers_mutex_);
    for (const auto& friend_ : friends_) {
        if (friend_.domain == domain) {
            return friend_;
        }
    }
    return std::nullopt;
}

std::vector<friend_pin> instance::friends() const {
    std::lock_guard lock(peers_mutex_);
    return friends_;
}

void instance::pin_peer(const friend_pin& pin) {
    std::lock_guard lock(peers_mutex_);
    for (auto& existing : friends_) {
        if (existing.domain == pin.domain) {
            existing = pin;
            return;
        }
    }
    friends_.push_back(pin);
}

void instance::unpin_peer(std::string_view domain) {
    std::lock_guard lock(peers_mutex_);
    std::erase_if(friends_, [&](const friend_pin& pin) { return pin.domain == domain; });
}

void instance::attach_clock(const std::shared_ptr<net::steady_timer>& clock) {
    clock_ = clock;
}

void instance::kick() {
    // Cancelling the pending wait wakes the loop early; the loop checks
    // stopping() to tell a kick apart from a shutdown cancel.
    if (const auto clock = clock_.lock()) {
        clock->cancel();
    }
}

void instance::shutdown() {
    stopping_.store(true);
    kick();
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
    // Key header carries the SENDER fingerprint; match it to a pinned peer.
    const auto key_header = req["X-Ether-Key"];
    if (key_header.empty()) {
        return std::nullopt;
    }
    std::optional<friend_pin> sender;
    {
        std::lock_guard lock(peers_mutex_);
        for (const auto& friend_ : friends_) {
            if (friend_.fingerprint == key_header) {
                sender = friend_;
            }
        }
    }
    if (!sender.has_value()) {
        return std::nullopt;
    }
    return verify_request_with(req, now, *sender);
}

std::optional<friend_pin> instance::verify_request_with(const http::request& req, std::int64_t now,
                                                        const friend_pin& claimed) {
    const auto timestamp = req["X-Ether-Timestamp"];
    const auto nonce = req["X-Ether-Nonce"];
    const auto signature = req["X-Ether-Signature"];
    if (timestamp.empty() || nonce.empty() || signature.empty()) {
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
    const std::string nonce_tail = std::string{nonce} + "\n" + domain_ + "\n" + claimed.fingerprint;
    const std::string data = signing_string(req.method_string(), req.target(),
                                            sha256_hex(req.body()), timestamp, nonce_tail);
    if (!ed25519_verify(claimed.public_key_b64, data, signature)) {
        return std::nullopt;
    }
    // Replay: one nonce per sender inside the timestamp window, ringed per peer so a
    // flood of one peer's valid requests cannot evict another peer's entries.
    std::lock_guard lock(peers_mutex_);
    auto slot = seen_.find(std::string{claimed.domain});
    if (slot == seen_.end()) {
        if (seen_.size() >= kMaxTrackedPeers) {
            const auto victim =
                std::min_element(seen_.begin(), seen_.end(), [](const auto& a, const auto& b) {
                    return a.second.size() < b.second.size();
                });
            seen_.erase(victim);
        }
        slot = seen_.emplace(std::string{claimed.domain}, std::deque<std::string>{}).first;
    }
    auto& ring = slot->second;
    if (std::find(ring.begin(), ring.end(), std::string{nonce}) != ring.end()) {
        return std::nullopt;
    }
    ring.push_back(std::string{nonce});
    if (ring.size() > kNoncePerPeer) {
        ring.pop_front();
    }
    return claimed;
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

// "bob@b.ca" seen from b.ca resolves to the LOCAL bob (domain = ''); from anywhere else it
// resolves to (or creates) a shadow row; key_domain pins key writes to the emitter's citizens.
net::awaitable<std::string> resolve_principal(db::pool& pool, std::string_view my_domain,
                                              std::string_view principal,
                                              std::string_view chat_public_key = {},
                                              std::string_view key_domain = {}) {
    const auto at = principal.find('@');
    const std::string username{principal.substr(0, at)};
    const std::string domain =
        at == std::string::npos ? std::string{my_domain} : std::string{principal.substr(at + 1)};
    const bool local = domain.empty() || domain == my_domain;
    const std::string lookup_domain = local ? std::string{} : domain;
    const bool key_trusted = !local && !key_domain.empty() && domain == key_domain;
    auto rows =
        co_await pool.query("SELECT id::text FROM users WHERE username = $1 AND domain = $2",
                            params_of(username, lookup_domain));
    // A shadow may already exist keyless. The key arriving with a later event is the freshest
    // fact about the remote user — store it, or conversations wedge on key coverage forever.
    const std::string id{rows.rows.empty() ? std::string{} : *rows.rows[0].cells[0]};
    if (!rows.rows.empty()) {
        if (!key_trusted || chat_public_key.empty() ||
            !sync::is_p256_spki(std::string{chat_public_key})) {
            co_return id;
        }
        co_await pool.query(
            "INSERT INTO chat_identities (user_id, public_key) VALUES ($1::uuid, $2) "
            "ON CONFLICT (user_id) DO UPDATE SET public_key = EXCLUDED.public_key",
            params_of(id, std::string{chat_public_key}));
        co_return id;
    }
    if (local) {
        throw http::http_error{http::status::not_found, "Unknown principal",
                               "no local user " + username};
    }
    const auto created = co_await pool.query(
        "INSERT INTO users (username, domain, pass_hash) VALUES ($1, $2, '!fed-shadow') "
        "RETURNING id::text",
        params_of(username, domain));
    const std::string fresh{*created.rows[0].cells[0]};
    if (key_trusted && !chat_public_key.empty() &&
        sync::is_p256_spki(std::string{chat_public_key})) {
        co_await pool.query(
            "INSERT INTO chat_identities (user_id, public_key) VALUES ($1::uuid, $2) "
            "ON CONFLICT (user_id) DO NOTHING",
            params_of(fresh, std::string{chat_public_key}));
    }
    co_return fresh;
}

std::string principal_part(const json::value& value) {
    return std::string{value.as_string()};
}

// Finds the local row for a federated conversation: a mirror tagged with the emitter's domain,
// or our home row whose id IS the origin uuid. The flag is authority: friends never mutate homes.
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

// "bob" and "bob@<my domain>" name a LOCAL user; a friend may only speak about its own users
// inside our home conversations, so require the explicit @<emitter> form there.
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

// Installs (or repairs) a replicated key bag. wrapped_by is who actually sealed it — writing
// the recipient would mis-unwrap; the wrapper's key is snapshotted to survive their departure.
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

// Hostname-plausible domains only: the name feeds fingerprint cards, outbox addressing and
// array-literal queries, and dial-out routes must refuse junk before any round trip.
bool plausible_domain(std::string_view domain) {
    if (domain.empty() || domain.size() > 253) {
        return false;
    }
    for (const char c : domain) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '.' || c == '-';
        if (!ok) {
            return false;
        }
    }
    return domain.front() != '.' && domain.front() != '-' && domain.back() != '.' &&
           domain.back() != '-' && domain.find("..") == std::string_view::npos;
}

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
                // The mirror keeps the home's uuid as its own id: the SPA salts key wraps and
                // message AAD with the conversation id — a fresh local id breaks every unwrap.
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
                        pool, my_domain, principal_part(member.at("principal")), member_key,
                        emitter_domain);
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
                if (principal.find('@') == std::string::npos) {
                    // Bare names resolve against our LOCAL users, so they are
                    // forgeries on every locus: citizens carry @<emitter>.
                    spdlog::warn("federation: ignored membership for bare principal");
                    continue;
                }
                if (locus->home) {
                    // The home owns membership: a friend may only speak for its own citizens —
                    // adds or mirror-side leaves. Foreign principals/removes are ignored.
                    if (!principal_on_domain(principal, emitter_domain)) {
                        spdlog::warn(
                            "federation: ignored non-friend principal on home conversation");
                        continue;
                    }
                }
                // The membership event carries the newcomer's chat key.
                const std::string user_id = co_await resolve_principal(
                    pool, my_domain, principal,
                    payload.contains("public_key") && payload.at("public_key").is_string()
                        ? std::string{payload.at("public_key").as_string()}
                        : std::string{},
                    emitter_domain);
                if (payload.at("action") == "remove") {
                    // The leaver's wraps go with them (mirroring home); the era they unwrapped
                    // only dies on the next rotation — flag it stale like a local leave.
                    const auto removed = co_await pool.query(
                        "DELETE FROM conversation_members WHERE conversation_id = $1::uuid AND "
                        "user_id = $2::uuid RETURNING 1",
                        params_of(locus->id, user_id));
                    co_await pool.query(
                        "DELETE FROM conversation_keys WHERE conversation_id = $1::uuid AND "
                        "user_id = $2::uuid",
                        params_of(locus->id, user_id));
                    co_await pool.query(
                        "UPDATE conversations SET keys_stale = true WHERE id = $1::uuid",
                        params_of(locus->id));
                    if (locus->home && !removed.rows.empty()) {
                        // Fan the removal out to the remaining mirrors: a leave applied here
                        // originated on the leaver's own server, and mirrors only otherwise
                        // hear membership from the home they mirror. Home-locus applies are
                        // the only ones that fan out, so propagation terminates.
                        const json::object removal{{"origin_uuid", origin},
                                                   {"principal", principal},
                                                   {"action", "remove"}};
                        auto mirrors = co_await pool.query(
                            "SELECT DISTINCT u.domain FROM conversation_members m "
                            "JOIN users u ON u.id = m.user_id "
                            "WHERE m.conversation_id = $1::uuid AND u.domain <> ''",
                            params_of(locus->id));
                        for (const auto& row : mirrors.rows) {
                            const std::string domain{*row.cells[0]};
                            if (domain == emitter_domain) {
                                continue;
                            }
                            co_await fed::outbox_append(pool, domain, "membership", removal);
                        }
                    }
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
                    // A replace is the home's hard cut: eras below the new one die here too, or
                    // this server keeps decrypting messages the home already sealed away.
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
                // Messages are always emitted by the sender's own server, so the citizen
                // check runs on every locus: a bare/foreign sender would resolve locally.
                if (!principal_on_domain(sender_principal, emitter_domain)) {
                    spdlog::warn("federation: ignored message from non-friend sender {} on {}",
                                 sender_principal, emitter_domain);
                    continue;
                }
                const std::string sender =
                    co_await resolve_principal(pool, my_domain, sender_principal);
                // A forged principal must not inject messages as a non-member.
                if (!co_await is_member(pool, locus->id, sender)) {
                    spdlog::warn("federation: ignored message from non-member {} on {}",
                                 sender_principal, emitter_domain);
                    continue;
                }
                // A block always outranks the graph, mirror-side too: skip the
                // message AND its unread fan-out either direction of blocking.
                const auto member_rows =
                    co_await pool.query("SELECT u.id::text FROM conversation_members m JOIN users "
                                        "u ON u.id = m.user_id "
                                        "WHERE m.conversation_id = $1::uuid AND u.id <> $2::uuid",
                                        params_of(locus->id, sender));
                std::string others;
                for (const auto& row : member_rows.rows) {
                    if (!others.empty()) {
                        others += ',';
                    }
                    others += *row.cells[0];
                }
                if (!others.empty()) {
                    auto blocked = co_await pool.query(
                        "SELECT 1 FROM user_blocks WHERE (blocker = $1::uuid AND blocked "
                        "= ANY($2::uuid[])) "
                        "OR (blocker = ANY($2::uuid[]) AND blocked = $1::uuid)",
                        params_of(sender, "{" + others + "}"));
                    if (!blocked.rows.empty()) {
                        spdlog::warn("federation: dropped message from blocked sender {} on {}",
                                     sender_principal, emitter_domain);
                        continue;
                    }
                }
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
                // Unread badges for LOCAL members only when the message is new: at-least-once
                // redelivery must not duplicate notifications.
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
            } else if (kind == "call-signal") {
                // Blind call signaling for federated conversations: relay the
                // sealed envelope to the local members the sender named.
                // Nothing persists and no notification fires — the recipient's
                // device must be online for a call to exist at all.
                const std::string origin{principal_part(payload.at("origin_uuid"))};
                const auto locus = co_await conversation_by_origin(pool, emitter_domain, origin);
                if (!locus.has_value()) {
                    continue;
                }
                const std::string sender_principal = principal_part(payload.at("sender"));
                // Same citizen rule as messages: the sender's own server emits call
                // signals, so a foreign/bare sender would resolve to a LOCAL user.
                if (!principal_on_domain(sender_principal, emitter_domain)) {
                    spdlog::warn("federation: ignored call signal from non-friend sender {} on {}",
                                 sender_principal, emitter_domain);
                    continue;
                }
                const std::string sender =
                    co_await resolve_principal(pool, my_domain, sender_principal);
                // Same member gate as messages.
                if (!co_await is_member(pool, locus->id, sender)) {
                    spdlog::warn("federation: ignored call signal from non-member {} on {}",
                                 sender_principal, emitter_domain);
                    continue;
                }
                // Canonical principals of this server's citizens in the call.
                const auto members =
                    co_await pool.query("SELECT u.id::text, u.username, u.domain "
                                        "FROM conversation_members m JOIN users u "
                                        "ON u.id = m.user_id "
                                        "WHERE m.conversation_id = $1::uuid "
                                        "AND (u.domain = '' OR u.domain = $2)",
                                        params_of(locus->id, std::string{my_domain}));
                const auto& to = payload.at("to").as_array();
                // pg_notify dies at 8000 bytes: mirror the local relay's caps.
                const auto& blob = payload.at("blob").as_string();
                const auto& iv = payload.at("iv").as_string();
                if (blob.empty() || blob.size() > 6 * 1024 || iv.empty() || iv.size() > 64) {
                    spdlog::warn("federation: dropped oversized call signal from {}",
                                 emitter_domain);
                    continue;
                }
                const json::object envelope{{"call", json::object{{"cid", locus->id},
                                                                  {"from", sender},
                                                                  {"blob", std::string{blob}},
                                                                  {"iv", std::string{iv}}}}};
                const std::string frame = json::serialize(envelope);
                for (const auto& row : members.rows) {
                    const std::string domain = row.cells[2].value_or("");
                    const std::string principal =
                        std::string{*row.cells[1]} + "@" +
                        (domain.empty() ? std::string{my_domain} : domain);
                    const bool named = std::any_of(to.begin(), to.end(), [&](const auto& item) {
                        return item.is_string() && std::string{item.as_string()} == principal;
                    });
                    if (named) {
                        co_await pool.query("SELECT pg_notify('ether_journal', $1)",
                                            {"call:" + *row.cells[0] + ":" + frame});
                    }
                }
            } else if (kind == "receipt") {
                const std::string origin{principal_part(payload.at("origin_uuid"))};
                const auto locus = co_await conversation_by_origin(pool, emitter_domain, origin);
                if (!locus.has_value()) {
                    continue;
                }
                const std::string principal = principal_part(payload.at("principal"));
                // Receipts are emitted by the reader's own server: same citizen
                // rule as messages on every locus.
                if (!principal_on_domain(principal, emitter_domain)) {
                    spdlog::warn("federation: ignored receipt for non-friend principal {} on {}",
                                 principal, emitter_domain);
                    continue;
                }
                const std::string user_id = co_await resolve_principal(pool, my_domain, principal);
                // A receipt marks THIS conversation read for the reader: the
                // reader has to be a member of it.
                if (!co_await is_member(pool, locus->id, user_id)) {
                    spdlog::warn("federation: ignored receipt for non-member {} on {}", principal,
                                 emitter_domain);
                    continue;
                }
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
                // Mirror-side read; the home's shadow copy follows. Pinning to the emitter's
                // citizen keeps a peer from retiring arbitrary local bells by uuid.
                co_await pool.query(
                    "UPDATE notifications n SET read_at = now() FROM users u "
                    "WHERE n.id = $1::uuid AND n.read_at IS NULL AND n.user_id = u.id "
                    "AND u.domain = $2",
                    params_of(principal_part(payload.at("uuid")), std::string{emitter_domain}));
            } else if (kind == "grant" || kind == "grant-revoked" || kind == "space-meta" ||
                       kind == "space-deleted") {
                // Space access rides admin-paired channels only: a TOFU social pin carries chat
                // and friendships, never spaces — a social peer must not fabricate listings.
                auto paired = co_await pool.query(
                    "SELECT 1 FROM federation_peers WHERE domain = $1 AND mode = 'paired'",
                    params_of(std::string{emitter_domain}));
                if (paired.rows.empty()) {
                    spdlog::warn("federation: ignored space event from non-paired {}",
                                 emitter_domain);
                    continue;
                }
                // Space grants crossing the pair: the origin enforces access live on every
                // proxied request — this registry only feeds Shared-with-me and proxy routing.
                const std::string principal{principal_part(payload.at("principal"))};
                if (!principal_on_domain(principal, my_domain)) {
                    continue; // not our citizen
                }
                const std::string user_id = co_await resolve_principal(pool, my_domain, principal);
                const std::string space_id{principal_part(payload.at("space_id"))};
                if (kind == "grant") {
                    co_await pool.query(
                        "INSERT INTO federation_space_access (user_id, origin_domain, "
                        "origin_space_id, space_name, space_kind, owner_username, role) "
                        "VALUES ($1::uuid, $2, $3::uuid, $4, $5, $6, $7) "
                        "ON CONFLICT (user_id, origin_domain, origin_space_id) DO UPDATE SET "
                        "space_name = $4, space_kind = $5, owner_username = $6, role = $7",
                        params_of(user_id, std::string{emitter_domain}, space_id,
                                  std::string{payload.at("space_name").as_string()},
                                  std::string{payload.at("space_kind").as_string()},
                                  std::string{payload.at("owner_username").as_string()},
                                  std::string{payload.at("role").as_string()}));
                    co_await sync::notify_user(
                        pool, user_id, "space",
                        std::string{payload.at("owner_username").as_string()} + " shared " +
                            std::string{payload.at("space_name").as_string()} + " with you",
                        "role: " + std::string{payload.at("role").as_string()}, "#/s/" + space_id,
                        space_id);
                } else if (kind == "grant-revoked") {
                    co_await pool.query(
                        "DELETE FROM federation_space_access WHERE user_id = $1::uuid "
                        "AND origin_domain = $2 AND origin_space_id = $3::uuid",
                        params_of(user_id, std::string{emitter_domain}, space_id));
                } else if (kind == "space-meta") {
                    co_await pool.query(
                        "UPDATE federation_space_access SET space_name = $3, "
                        "owner_username = $4 WHERE origin_domain = $1 AND "
                        "origin_space_id = $2::uuid",
                        params_of(std::string{emitter_domain}, space_id,
                                  std::string{payload.at("space_name").as_string()},
                                  std::string{payload.at("owner_username").as_string()}));
                } else {
                    co_await pool.query(
                        "DELETE FROM federation_space_access WHERE origin_domain = $1 "
                        "AND origin_space_id = $2::uuid",
                        params_of(std::string{emitter_domain}, space_id));
                }
            } else if (kind == "friend-request" || kind == "friend-response" ||
                       kind == "friend-remove") {
                // The social graph crossing the pair: both principals resolve here (local to its
                // account, remote to/creating its shadow) so each side stores its own orientation.
                const std::string requester{principal_part(payload.at("requester"))};
                const std::string addressee{principal_part(payload.at("addressee"))};
                if (!principal_on_domain(requester, my_domain) &&
                    !principal_on_domain(addressee, my_domain)) {
                    continue; // not our pair — a friend-of-friends leak, ignore
                }
                // The emitter must be a party's own server, or a paired peer could
                // rewrite the graph of a pair it merely relays for.
                const bool requester_local = principal_on_domain(requester, my_domain);
                const bool addressee_local = principal_on_domain(addressee, my_domain);
                if (requester_local && addressee_local) {
                    continue; // a friendship between locals never crosses the wire
                }
                const bool emitter_owns = kind == "friend-request"
                                              ? principal_on_domain(requester, emitter_domain)
                                              : principal_on_domain(requester, emitter_domain) ||
                                                    principal_on_domain(addressee, emitter_domain);
                if (!emitter_owns) {
                    spdlog::warn("federation: ignored {} from non-owning {}", kind, emitter_domain);
                    continue;
                }
                const std::string requester_id =
                    co_await resolve_principal(pool, my_domain, requester);
                const std::string addressee_id =
                    co_await resolve_principal(pool, my_domain, addressee);
                if (co_await sync::is_blocked(pool, requester_id, addressee_id)) {
                    // A block always outranks the graph: skip the event.
                    continue;
                }
                // Only the emitter's own citizen's key is accepted, and only if
                // valid — the shadow must be wrappable from the moment the graph lands.
                if (const auto* key = payload.if_contains("chat_key");
                    key != nullptr && key->is_string()) {
                    const std::string chat_key{key->as_string()};
                    const std::string key_owner =
                        principal_on_domain(requester, emitter_domain) && !requester_local
                            ? requester_id
                        : principal_on_domain(addressee, emitter_domain) && !addressee_local
                            ? addressee_id
                            : std::string{};
                    if (!chat_key.empty() && !key_owner.empty() && sync::is_p256_spki(chat_key)) {
                        co_await pool.query(
                            "INSERT INTO chat_identities (user_id, public_key) "
                            "VALUES ($1::uuid, $2) ON CONFLICT (user_id) DO UPDATE SET "
                            "public_key = EXCLUDED.public_key",
                            params_of(key_owner, chat_key));
                    }
                }
                if (kind == "friend-remove") {
                    co_await pool.query(
                        "DELETE FROM friendships WHERE (requester = $1::uuid AND "
                        "addressee = $2::uuid) OR (requester = $2::uuid AND addressee = $1::uuid)",
                        params_of(requester_id, addressee_id));
                } else {
                    const std::string state{principal_part(payload.at("state"))};
                    // States pin to their event kind: a request may only ask, a response only
                    // answers — an accepted on a request would pair users with no consent step.
                    const bool legal = kind == "friend-request"
                                           ? state == "pending"
                                           : state == "accepted" || state == "denied";
                    if (!legal) {
                        spdlog::warn("federation: ignored {} with state {}", kind, state);
                        continue;
                    }
                    // A response answers a request that exists here: without a pending
                    // row in either orientation, an accepted would fabricate consent.
                    if (kind == "friend-response") {
                        const auto pending = co_await pool.query(
                            "SELECT 1 FROM friendships WHERE state = 'pending' AND "
                            "((requester = $1::uuid AND addressee = $2::uuid) OR "
                            "(requester = $2::uuid AND addressee = $1::uuid))",
                            params_of(requester_id, addressee_id));
                        if (pending.rows.empty()) {
                            spdlog::warn("federation: ignored {} with no pending request", kind);
                            continue;
                        }
                    }
                    // accepted outranks everything: a stale pending replay
                    // must not demote an established friendship.
                    co_await pool.query(
                        "INSERT INTO friendships (requester, addressee, state, responded_at) "
                        "VALUES ($1::uuid, $2::uuid, $3, "
                        "CASE WHEN $3 = 'pending' THEN NULL ELSE now() END) "
                        "ON CONFLICT (requester, addressee) DO UPDATE SET state = $3, "
                        "responded_at = CASE WHEN $3 = 'pending' THEN NULL ELSE now() END "
                        "WHERE friendships.state <> 'accepted'",
                        params_of(requester_id, addressee_id, state));
                    auto id_rows = co_await pool.query(
                        "SELECT id::text FROM friendships WHERE requester = $1::uuid "
                        "AND addressee = $2::uuid",
                        params_of(requester_id, addressee_id));
                    const std::string friendship_id =
                        id_rows.rows.empty() ? "" : *id_rows.rows[0].cells[0];
                    if (kind == "friend-request" && principal_on_domain(addressee, my_domain)) {
                        const auto at = requester.find('@');
                        co_await sync::notify_user(pool, addressee_id, "friend",
                                                   requester.substr(0, at) +
                                                       " sent you a friend request",
                                                   "", "", friendship_id);
                    } else if (kind == "friend-response" && state == "accepted" &&
                               principal_on_domain(requester, my_domain)) {
                        const auto at = addressee.find('@');
                        co_await sync::notify_user(
                            pool, requester_id, "friend",
                            addressee.substr(0, at) + " accepted your friend request", "", "", "");
                    } else if (kind == "friend-response" && state == "denied" &&
                               principal_on_domain(addressee, my_domain)) {
                        // A cancelled/declined ask retires the bell: no actionable prompt for
                        // a request that no longer exists.
                        co_await pool.query("DELETE FROM notifications WHERE kind = 'friend' "
                                            "AND subject_id = $1 AND user_id = $2::uuid",
                                            params_of(friendship_id, addressee_id));
                    }
                }
            }
        } catch (const db::error& err) {
            // Transient infra failure: fail the whole batch so the sender keeps and re-sends
            // every row — skipping would prune an event never durably applied.
            throw;
        } catch (const std::exception& err) {
            // One malformed or stale event must not halt replication for the
            // pair forever: log, skip, and let the cursor advance.
            spdlog::warn("federation: skipped event ({}): {}", kind, err.what());
        }
        // Unknown kinds are ignored: forward compatibility between versions.
    }
}

// ---- endpoints -----------------------------------------------------------------

net::awaitable<int> revoke_peer(db::pool& pool, instance& fed, std::string_view domain);

void wire_federation_routes(http::router& routes, db::pool& pool, instance& fed) {
    // Pairing request: signed by the REQUESTER's claimed key (no pin yet) — verified inline
    // against the public key in the body. The admin's approve click is the trust act.
    routes.add(http::verb::post, "/federation/v1/pair/request",
               [&pool, &fed](const request& req, const params&) -> http::net::awaitable<response> {
                   const auto body = http::require_object(req);
                   const auto* domain_v = body.if_contains("domain");
                   const auto* key_v = body.if_contains("public_key");
                   const std::string domain{domain_v != nullptr && domain_v->is_string()
                                                ? std::string{domain_v->get_string()}
                                                : std::string{}};
                   const std::string public_key{key_v != nullptr && key_v->is_string()
                                                    ? std::string{key_v->get_string()}
                                                    : std::string{}};
                   if (domain.empty() || domain == fed.domain() || !plausible_domain(domain) ||
                       public_key.empty() || public_key.size() > 200) {
                       throw http::http_error{http::status::bad_request, "Invalid request",
                                              "bad domain or key"};
                   }
                   const friend_pin claimed{.domain = domain,
                                            .pair = "client",
                                            .public_key_b64 = public_key,
                                            .fingerprint = peer_fingerprint(public_key)};
                   const auto now = std::chrono::duration_cast<std::chrono::seconds>(
                                        std::chrono::system_clock::now().time_since_epoch())
                                        .count();
                   const auto verified =
                       fed.verify_request_with(req, static_cast<std::int64_t>(now), claimed);
                   if (!verified.has_value()) {
                       throw http::http_error{http::status::unauthorized, "Bad signature",
                                              "the pairing request does not match its key"};
                   }
                   if (fed.friend_by_domain(domain).has_value()) {
                       // Already paired: the poll flips to approved on the
                       // requester's side from this response.
                       co_return http::make_json(
                           http::status::ok,
                           http::json::object{{"state", "approved"},
                                              {"domain", fed.domain()},
                                              {"public_key", fed.public_key_b64()},
                                              {"fingerprint", fed.fingerprint()}});
                   }
                   // The landing IS the peer asking: our own pending outbound ask flips inbound
                   // too — one ask at a time, only the receiver approves, nothing auto-pairs.
                   co_await pool.query(
                       "INSERT INTO federation_pair_requests "
                       "(domain, public_key, fingerprint, state) "
                       "VALUES ($1, $2, $3, 'pending') ON CONFLICT (domain) DO UPDATE SET "
                       "public_key = EXCLUDED.public_key, fingerprint = EXCLUDED.fingerprint, "
                       "state = 'pending', outbound = false, "
                       "requested_at = now()",
                       {domain, public_key, claimed.fingerprint});
                   co_return http::make_json(http::status::ok, json::object{{"state", "pending"}});
               });

    // Pairing status, polled by the requester: signature verified inline against the pending
    // request's stored key; the approved payload carries our public key — the identity to pin.
    routes.add(http::verb::get, "/federation/v1/pair/status",
               [&pool, &fed](const request& req, const params&) -> http::net::awaitable<response> {
                   const auto key_header = req["X-Ether-Key"];
                   if (key_header.empty()) {
                       throw http::http_error{http::status::unauthorized, "Missing key"};
                   }
                   auto rows = co_await pool.query(
                       "SELECT public_key, state, domain FROM federation_pair_requests "
                       "WHERE fingerprint = $1 ORDER BY requested_at DESC LIMIT 1",
                       {std::string{key_header}});
                   if (rows.rows.empty()) {
                       throw http::http_error{http::status::not_found, "No pairing request"};
                   }
                   const std::string public_key{rows.rows[0].cells[0].value_or("")};
                   const std::string state{rows.rows[0].cells[1].value_or("pending")};
                   const std::string domain{rows.rows[0].cells[2].value_or("")};
                   const friend_pin claimed{.domain = domain,
                                            .pair = "client",
                                            .public_key_b64 = public_key,
                                            .fingerprint = std::string{key_header}};
                   const auto now = std::chrono::duration_cast<std::chrono::seconds>(
                                        std::chrono::system_clock::now().time_since_epoch())
                                        .count();
                   if (!fed.verify_request_with(req, static_cast<std::int64_t>(now), claimed)
                            .has_value()) {
                       throw http::http_error{http::status::unauthorized, "Bad signature"};
                   }
                   // Approval state lives in the peers table: the request row is
                   // only the pre-approval key record.
                   auto peer = fed.friend_by_domain(claimed.domain);
                   const std::string effective = peer.has_value() ? "approved" : state;
                   if (effective != "approved") {
                       co_return http::make_json(http::status::ok,
                                                 http::json::object{{"state", effective}});
                   }
                   co_return http::make_json(
                       http::status::ok, http::json::object{{"state", "approved"},
                                                            {"domain", fed.domain()},
                                                            {"public_key", fed.public_key_b64()},
                                                            {"fingerprint", fed.fingerprint()}});
               });

    // Scoped session mint: a peer vouches for its own citizen (citizenship checked below) and
    // gets a short-lived bearer token for that user's shadow, whose ops the home proxies here.
    routes.add(http::verb::post, "/federation/v1/space-session",
               [&pool, &fed](const request& req, const params&) -> http::net::awaitable<response> {
                   const std::string sender{req["X-Ether-Verified-Domain"]};
                   if (sender.empty()) {
                       throw http::http_error{http::status::unauthorized, "Unauthorized"};
                   }
                   // Space sessions are the paired-only channel's plumbing:
                   // a TOFU social pin gets chat and friendships, not this.
                   auto paired = co_await pool.query(
                       "SELECT 1 FROM federation_peers WHERE domain = $1 AND mode = 'paired'",
                       params_of(sender));
                   if (paired.rows.empty()) {
                       throw http::http_error{http::status::forbidden, "Not paired",
                                              "space sessions need an admin-approved pairing"};
                   }
                   const auto body = http::require_object(req);
                   const std::string principal{principal_part(body.at("principal"))};
                   if (!principal_on_domain(principal, sender)) {
                       throw http::http_error{http::status::forbidden, "Forbidden",
                                              "the principal is not a citizen of your domain"};
                   }
                   const std::string user_id =
                       co_await resolve_principal(pool, fed.domain(), principal);
                   const std::string token =
                       co_await auth::issue_session(pool, user_id, std::chrono::seconds{3600});
                   co_return http::make_json(http::status::ok, json::object{{"token", token}});
               });

    // Peer-signed revocation notice (still-pinned key, middleware-verified): both sides
    // converge when either admin revokes; without it the revoked peer keeps dialing.
    routes.add(http::verb::post, "/federation/v1/pair/revoke",
               [&pool, &fed](const request& req, const params&) -> http::net::awaitable<response> {
                   const std::string sender{req["X-Ether-Verified-Domain"]};
                   if (sender.empty()) {
                       throw http::http_error{http::status::unauthorized, "Unauthorized"};
                   }
                   const auto pruned = co_await revoke_peer(pool, fed, sender);
                   spdlog::info("federation with {} revoked by the peer (pruned {})", sender,
                                pruned);
                   co_return http::make_json(http::status::ok, json::object{{"ok", true}});
               });

    // A pending ask withdrawn by the asking server's admin: verified inline against the landed
    // key; severs an existing pairing like a revoke — a cancelled ask leaves no one-sided pair.
    routes.add(http::verb::post, "/federation/v1/pair/withdraw",
               [&pool, &fed](const request& req, const params&) -> http::net::awaitable<response> {
                   const auto body = http::require_object(req);
                   const std::string domain{body.if_contains("domain") != nullptr &&
                                                    body.at("domain").is_string()
                                                ? std::string{body.at("domain").as_string()}
                                                : std::string{}};
                   auto rows = co_await pool.query(
                       "SELECT public_key FROM federation_pair_requests WHERE domain = $1",
                       {domain});
                   if (rows.rows.empty() || !rows.rows[0].cells[0].has_value()) {
                       // Nothing was ever asked of us under that key.
                       throw http::http_error{http::status::not_found, "No pairing request"};
                   }
                   const std::string public_key{*rows.rows[0].cells[0]};
                   const friend_pin claimed{.domain = domain,
                                            .pair = "client",
                                            .public_key_b64 = public_key,
                                            .fingerprint = peer_fingerprint(public_key)};
                   const auto now = std::chrono::duration_cast<std::chrono::seconds>(
                                        std::chrono::system_clock::now().time_since_epoch())
                                        .count();
                   if (!fed.verify_request_with(req, static_cast<std::int64_t>(now), claimed)
                            .has_value()) {
                       throw http::http_error{http::status::unauthorized, "Bad signature"};
                   }
                   const auto pruned = co_await revoke_peer(pool, fed, domain);
                   spdlog::info("federation request from {} withdrawn (pruned {})", domain, pruned);
                   co_return http::make_json(http::status::ok, json::object{{"ok", true}});
               });

    // Handshake: identity probe for the admin "verify now" button and the
    // client loop's reachability check.
    routes.add(http::verb::get, "/federation/v1/ping",
               [&fed](const request&, const params&) -> http::net::awaitable<response> {
                   co_return http::make_json(
                       http::status::ok, http::json::object{{"domain", fed.domain()},
                                                            {"fingerprint", fed.fingerprint()}});
               });

    // TOFU introduce: signed inline against the claimed key (no pin yet); recipient binding
    // proves it is for us. The answer is uniform — it never says whether the target exists;
    // the pin lands 'social' (admin-visible) only when the target is real.
    const auto introduce_limiter = std::make_shared<http::rate_limiter>();
    routes.add(
        http::verb::post, "/federation/v1/social/introduce",
        [&pool, &fed, introduce_limiter](const request& req,
                                         const params&) -> http::net::awaitable<response> {
            const auto body = http::require_object(req);
            const auto* requester_v = body.if_contains("requester");
            const auto* target_v = body.if_contains("target");
            const auto* key_v = body.if_contains("public_key");
            const std::string requester{requester_v != nullptr && requester_v->is_string()
                                            ? std::string{requester_v->get_string()}
                                            : std::string{}};
            const std::string target{target_v != nullptr && target_v->is_string()
                                         ? std::string{target_v->get_string()}
                                         : std::string{}};
            const std::string public_key{key_v != nullptr && key_v->is_string()
                                             ? std::string{key_v->get_string()}
                                             : std::string{}};
            const auto at = requester.rfind('@');
            const std::string domain =
                at == std::string::npos ? std::string{} : requester.substr(at + 1);
            const std::string requester_name =
                at == std::string::npos ? std::string{} : requester.substr(0, at);
            if (requester_name.empty() || domain.empty() || domain == fed.domain() ||
                !plausible_domain(domain) || target.empty() || target.size() > 64 ||
                target.find('@') != std::string::npos || public_key.empty() ||
                public_key.size() > 200) {
                throw http::http_error{http::status::bad_request, "Invalid request",
                                       "expected requester user@domain, a bare target username and "
                                       "the sender's public key"};
            }
            const friend_pin claimed{.domain = domain,
                                     .pair = "client",
                                     .mode = "social",
                                     .public_key_b64 = public_key,
                                     .fingerprint = peer_fingerprint(public_key)};
            const auto now = std::chrono::duration_cast<std::chrono::seconds>(
                                 std::chrono::system_clock::now().time_since_epoch())
                                 .count();
            if (!fed.verify_request_with(req, static_cast<std::int64_t>(now), claimed)
                     .has_value()) {
                throw http::http_error{http::status::unauthorized, "Bad signature",
                                       "the introduce does not match its key"};
            }
            // Per-sender budget on the verified fingerprint: an introduces flood
            // must not hammer the DB or ring bells without end.
            if (!introduce_limiter->allow("introduce:" + claimed.fingerprint, 10,
                                          std::chrono::seconds{60})) {
                throw http::http_error{http::status::too_many_requests, "Too many requests",
                                       "introduce budget exhausted for this key"};
            }
            // The only target disclosure: one local user with a chat key.
            // Nothing else about this instance's people leaves here.
            auto target_rows =
                co_await pool.query("SELECT u.id::text, i.public_key FROM users u "
                                    "JOIN chat_identities i ON i.user_id = u.id "
                                    "WHERE u.username = $1 AND u.domain = '' AND NOT u.disabled "
                                    "AND u.deleted_at IS NULL AND i.public_key <> ''",
                                    params_of(target));
            // Only the pinned key may re-introduce: accepting another would let anyone reach us
            // replace a peer's identity — paired pins included. Rotation = admin revoke + re-pair.
            auto pinned_rows = co_await pool.query(
                "SELECT public_key FROM federation_peers WHERE domain = $1", params_of(domain));
            if (!pinned_rows.rows.empty() && *pinned_rows.rows[0].cells[0] != public_key) {
                spdlog::warn("federation: introduce for pinned {} carries a different key", domain);
                throw http::http_error{http::status::conflict, "Pinned under another key",
                                       "this server is already pinned under a different key"};
            }
            // Every outcome answers the same body: found and not-found must be
            // indistinguishable (username oracle) — and a miss leaves no shadow, no pin.
            const auto queued = [&fed] {
                return http::make_json(http::status::ok,
                                       json::object{{"queued", true},
                                                    {"domain", fed.domain()},
                                                    {"public_key", fed.public_key_b64()},
                                                    {"fingerprint", fed.fingerprint()}});
            };
            if (target_rows.rows.empty()) {
                co_return queued();
            }
            const std::string target_id{*target_rows.rows[0].cells[0]};
            // The requester's shadow only materializes once the target is
            // real: probes for absent people must not litter shadows.
            const std::string requester_id =
                co_await resolve_principal(pool, fed.domain(), requester);
            if (co_await sync::is_blocked(pool, requester_id, target_id)) {
                // A block outranks the graph — and the requester learns
                // nothing about why.
                co_return queued();
            }
            // Their chat key rides the same request, or conversations with
            // the new friend wedge on key coverage. Junk is not stored.
            if (const auto* ck = body.if_contains("chat_key"); ck != nullptr && ck->is_string()) {
                const std::string chat_key{ck->as_string()};
                if (!chat_key.empty() && sync::is_p256_spki(chat_key)) {
                    co_await pool.query("INSERT INTO chat_identities (user_id, public_key) "
                                        "VALUES ($1::uuid, $2) ON CONFLICT (user_id) DO UPDATE SET "
                                        "public_key = EXCLUDED.public_key",
                                        params_of(requester_id, chat_key));
                }
            }
            // Ring the bell only when this introduce actually changed the row:
            // an identical re-send (or an accepted friendship) stays silent.
            auto existing_state = co_await pool.query(
                "SELECT state FROM friendships WHERE requester = $1::uuid AND addressee = $2::uuid",
                params_of(requester_id, target_id));
            const bool changed =
                existing_state.rows.empty() || *existing_state.rows[0].cells[0] == "denied";
            // Pending row in the receiver's orientation, same rules as the
            // outbox applier: an accepted friendship is never demoted.
            co_await pool.query(
                "INSERT INTO friendships (requester, addressee, state) "
                "VALUES ($1::uuid, $2::uuid, 'pending') "
                "ON CONFLICT (requester, addressee) DO UPDATE SET state = 'pending', "
                "responded_at = NULL, created_at = now() "
                "WHERE friendships.state <> 'accepted'",
                params_of(requester_id, target_id));
            // The bell carries the friendship row id: accept/deny retire it
            // by that subject.
            auto intro_id =
                co_await pool.query("SELECT id::text FROM friendships WHERE requester = $1::uuid "
                                    "AND addressee = $2::uuid",
                                    params_of(requester_id, target_id));
            if (changed) {
                co_await sync::notify_user(pool, target_id, "friend",
                                           requester_name + " sent you a friend request", "", "",
                                           intro_id.rows.empty() ? "" : *intro_id.rows[0].cells[0]);
            }
            // TOFU pin: a fresh domain lands 'social'; the guarded path above kept an existing
            // row's key — mode and role are never touched here.
            co_await pool.query(
                "INSERT INTO federation_peers (domain, public_key, pair, mode) "
                "VALUES ($1, $2, $3, 'social') "
                "ON CONFLICT (domain) DO UPDATE SET public_key = EXCLUDED.public_key, "
                "updated_at = now()",
                params_of(domain, public_key,
                          fed.domain() < domain ? std::string{"client"} : std::string{"server"}));
            auto pin_rows = co_await pool.query(
                "SELECT pair, mode FROM federation_peers WHERE domain = $1", params_of(domain));
            fed.pin_peer(friend_pin{.domain = domain,
                                    .pair = *pin_rows.rows[0].cells[0],
                                    .mode = *pin_rows.rows[0].cells[1],
                                    .public_key_b64 = public_key,
                                    .fingerprint = claimed.fingerprint});
            spdlog::info("federation: social pin {} (key {}) via friend request from {}", domain,
                         claimed.fingerprint, requester_name);
            co_return queued();
        });

    // Directory lookup: the chat public key of one of OUR local users, so
    // the friend can wrap a conversation key for them. Public data.
    routes.add(
        http::verb::get, "/federation/v1/directory/{username}",
        [&pool, &fed](const request&, const params& p) -> http::net::awaitable<response> {
            auto rows = co_await pool.query(
                "SELECT i.public_key FROM chat_identities i JOIN users u ON u.id = i.user_id "
                "WHERE u.username = $1 AND u.domain = '' AND NOT u.disabled "
                "AND u.deleted_at IS NULL",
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

    // The friend pulls OUR outbox for ITS domain; filtering by the verified sender makes this
    // a per-friend queue — unfiltered, a hub's spokes would read and delete each other's rows.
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
            // Prune through the ACKED cursor only: rows in a response that never lands must
            // still be here for the next pull. Re-delivery is safe — applier writes are idempotent.
            if (after > 0) {
                co_await pool.query("DELETE FROM federation_outbox WHERE domain = $2 AND seq <= $1",
                                    params_of(std::to_string(after), sender));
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
                   // server.cpp verified the signature and stamped X-Ether-Verified-Domain — a
                   // client-supplied header never names the emitter (set() overwrites).
                   const std::string domain{req["X-Ether-Verified-Domain"]};
                   const auto emitter = fed.friend_by_domain(domain);
                   if (!emitter.has_value()) {
                       throw http::http_error{http::status::forbidden, "Unknown sender",
                                              "key is not a pinned friend"};
                   }
                   co_await apply_events(pool, fed.domain(), emitter->domain, body.at("events"));
                   co_return http::make_json(http::status::ok, http::json::object{{"ok", true}});
               });
}

// ---- signed client --------------------------------------------------------------

// One HTTPS round trip, transport only: callers build headers and decide whether the response
// signature is verified (pinned peer's can be; pre-pairing counterpart's cannot).
net::awaitable<beast::http::response<beast::http::string_body>>
transport(const net::any_io_executor& ex, std::string_view dial_host, std::string_view target,
          beast::http::verb verb, const std::string& body_text,
          const std::vector<std::pair<std::string, std::string>>& headers,
          std::size_t body_limit = 16 * 1024 * 1024) {
    using tcp = net::ip::tcp;
    const std::string dial_url = "https://" + std::string{dial_host} + std::string{target};
    const auto parsed = boost::urls::parse_uri(dial_url);
    if (!parsed.has_value()) {
        throw http::http_error{http::status::bad_gateway, "Bad peer address",
                               std::string{dial_host}};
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
    beast::get_lowest_layer(stream).expires_after(std::chrono::seconds{30});
    co_await beast::get_lowest_layer(stream).async_connect(endpoints, net::use_awaitable);
    // The OpenSSL macro's C-style cast fires gcc -Wold-style-cast at the use site.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wold-style-cast"
    if (!SSL_set_tlsext_host_name(stream.native_handle(), host.c_str())) {
        throw http::http_error{http::status::bad_gateway, "SNI failed", host};
    }
#pragma GCC diagnostic pop
    co_await stream.async_handshake(ssl::stream_base::client, net::use_awaitable);

    beast::http::request<beast::http::string_body> req{verb, std::string{target}, 11};
    req.set(beast::http::field::host, host);
    req.set(beast::http::field::content_type, "application/json");
    for (const auto& [name, value] : headers) {
        req.set(name, value);
    }
    req.body() = body_text;
    req.prepare_payload();
    co_await beast::http::async_write(stream, req);

    beast::flat_buffer buffer;
    beast::http::response_parser<beast::http::string_body> parser;
    parser.body_limit(body_limit);
    co_await beast::http::async_read(stream, buffer, parser);
    co_return parser.release();
}

// Wraps transport() so DNS/connect/TLS failures surface as a mapped 502
// problem response instead of a raw system_error 500.
net::awaitable<beast::http::response<beast::http::string_body>>
dialed(const net::any_io_executor& ex, std::string_view dial_host, std::string_view target,
       beast::http::verb verb, const std::string& body_text,
       const std::vector<std::pair<std::string, std::string>>& headers,
       std::size_t body_limit = 16 * 1024 * 1024) {
    try {
        co_return co_await transport(ex, dial_host, target, verb, body_text, headers, body_limit);
    } catch (const http::http_error&) {
        throw;
    } catch (const std::exception& err) {
        throw http::http_error{http::status::bad_gateway, "Peer unreachable",
                               std::string{dial_host} + ": " + err.what()};
    }
}

net::awaitable<http::json::value> call(const net::any_io_executor& ex, const instance& fed,
                                       const friend_pin& friend_, std::string_view method,
                                       std::string_view target, const http::json::value& body) {
    const std::string body_text =
        body.kind() == http::json::kind::null ? "" : json::serialize(body);
    const auto headers = fed.sign_request(method, target, body_text, friend_.domain);
    auto res =
        co_await dialed(ex, friend_.domain, target, beast::http::string_to_verb(method), body_text,
                        {{"X-Ether-Key", headers.key},
                         {"X-Ether-Timestamp", headers.timestamp},
                         {"X-Ether-Nonce", headers.nonce},
                         {"X-Ether-Signature", headers.signature}});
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

// Signed json call for the pre-pairing window: the peer verifies our signature against the
// pending request; the response cannot be signature-verified — trust comes from the approval.
net::awaitable<http::json::value> pair_call(const net::any_io_executor& ex, const instance& fed,
                                            std::string_view peer_domain, std::string_view method,
                                            std::string_view target,
                                            const http::json::value& body) {
    const std::string body_text =
        body.kind() == http::json::kind::null ? "" : json::serialize(body);
    const auto headers = fed.sign_request(method, target, body_text, peer_domain);
    auto res =
        co_await dialed(ex, peer_domain, target, beast::http::string_to_verb(method), body_text,
                        {{"X-Ether-Key", headers.key},
                         {"X-Ether-Timestamp", headers.timestamp},
                         {"X-Ether-Nonce", headers.nonce},
                         {"X-Ether-Signature", headers.signature}});
    if (res.result_int() >= 400) {
        throw http::http_error{http::status::bad_gateway, "Peer rejected the request",
                               std::string{peer_domain}};
    }
    co_return res.body().empty() ? http::json::value{} : http::json::parse(res.body());
}

introduce_answer parse_introduce_answer(const http::json::object& answer) {
    // A peer still on the pre-uniform format says outright whether it found
    // anyone. A miss names nobody, so there is no key to pin.
    if (const auto* found = answer.if_contains("found"); found != nullptr && found->is_bool()) {
        if (!found->as_bool()) {
            return introduce_answer{.found = false, .public_key = {}, .fingerprint = {}};
        }
    }
    const auto text = [&answer](const char* key) {
        const auto* value = answer.if_contains(key);
        if (value == nullptr || !value->is_string() || value->get_string().empty()) {
            throw http::http_error{http::status::bad_gateway, "Peer lookup failed",
                                   std::string{"the peer's introduce answer lacks "} + key};
        }
        return std::string{value->as_string()};
    };
    introduce_answer out;
    out.public_key = text("public_key");
    out.fingerprint = text("fingerprint");
    return out;
}

net::awaitable<introduce_answer> introduce_call(const net::any_io_executor& ex, const instance& fed,
                                                std::string_view peer_domain,
                                                std::string_view requester_handle,
                                                std::string_view target_username,
                                                std::string_view requester_chat_key) {
    // Named: gcc's dangling analysis cannot see pair_call consumes the body
    // before its first suspension.
    const http::json::value body{http::json::object{
        {"requester", std::string{requester_handle}},
        {"target", std::string{target_username}},
        {"public_key", fed.public_key_b64()},
        {"chat_key", std::string{requester_chat_key}},
    }};
    const auto answer =
        co_await pair_call(ex, fed, peer_domain, "POST", "/federation/v1/social/introduce", body);
    // By value: gcc's dangling analysis distrusts coroutine locals here.
    const http::json::object obj = answer.as_object();
    // The answer is uniform ({"queued":true} + the peer's public identity):
    // whether the target exists is learned through the directory afterwards.
    co_return parse_introduce_answer(obj);
}

// Signed raw call: upstream status, content type and body pass through untouched — the
// cross-federation space proxy relays them to the requesting client verbatim.
net::awaitable<federation_response>
raw_call(const net::any_io_executor& ex, const instance& fed, const friend_pin& peer,
         std::string_view method, std::string_view target, std::string_view body,
         const std::vector<std::pair<std::string, std::string>>& extra_headers,
         std::size_t body_limit) {
    const auto headers = fed.sign_request(method, target, body, peer.domain);
    std::vector<std::pair<std::string, std::string>> wire{
        {{"X-Ether-Key", headers.key},
         {"X-Ether-Timestamp", headers.timestamp},
         {"X-Ether-Nonce", headers.nonce},
         {"X-Ether-Signature", headers.signature}}};
    for (const auto& header : extra_headers) {
        wire.push_back(header);
    }
    const beast::http::verb verb = beast::http::string_to_verb(std::string{method});
    auto res = co_await dialed(ex, peer.domain, target, verb, std::string{body}, wire, body_limit);
    if (!fed.verify_response(res, peer, headers.nonce)) {
        throw http::http_error{http::status::bad_gateway, "Bad gateway",
                               "peer response failed verification"};
    }
    federation_response out;
    out.status = static_cast<int>(res.result_int());
    out.content_type = std::string{res[beast::http::field::content_type]};
    out.body = std::move(res.body());
    co_return out;
}

// Short sha256 hex of a raw-key base64 string — the pairing fingerprint.
std::string peer_fingerprint(const std::string& public_key_b64) {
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

// ---- admin pairing & DR API ------------------------------------------------------

// Unpin, drop the peer row, deny any lingering request row, and prune this domain's
// shadows/mirrors/grants — friends, group members and chat participants survive for re-pair.
net::awaitable<int> revoke_peer(db::pool& pool, instance& fed, std::string_view domain) {
    fed.unpin_peer(domain);
    co_await pool.query("DELETE FROM federation_peers WHERE domain = $1", {std::string{domain}});
    co_await pool.query("UPDATE federation_pair_requests SET state = 'denied' WHERE domain = $1",
                        {std::string{domain}});
    // Space-access registry rows go with the pairing: they feed the prune keep-list, so
    // keeping them would pin this domain's shadows forever (ghost "Shared with me" listings).
    co_await pool.query("DELETE FROM federation_space_access WHERE origin_domain = $1",
                        {std::string{domain}});
    // Sync cursors are pairing-scoped, not domain-scoped: a peer whose database was rebuilt
    // restarts its outbox sequence at 1, and a kept pull cursor would silently skip its new
    // events. Re-pairing resyncs from zero — applies are idempotent and undelivered outbox
    // rows survive the reset.
    co_await pool.query("DELETE FROM federation_state WHERE domain = $1", {std::string{domain}});
    std::vector<std::string> keep;
    for (const auto& peer : fed.friends()) {
        keep.push_back(peer.domain);
    }
    for (const auto& kept : co_await sync::federation_keep_domains(pool)) {
        keep.push_back(kept);
    }
    co_return co_await sync::prune_federation_shadows(pool, keep);
}

// Admin federation API: pairing requests (approve/deny), peers
// (list/promote/revoke). Wired only when the instance exists.
void wire_federation_admin(http::router& routes, db::pool& pool, instance& fed) {
    const auto admin = [&pool](const request& req) -> net::awaitable<auth::user> {
        auto actor = co_await auth::require_user(pool, req);
        if (actor.role != "admin") {
            throw http::http_error{http::status::forbidden, "Forbidden", "admin only"};
        }
        co_return actor;
    };
    const auto audit = [&pool](const auth::user& actor, std::string action,
                               std::string target) -> net::awaitable<void> {
        co_await pool.query(
            "INSERT INTO audit_log (actor_id, actor, action, target) "
            "VALUES ($1::uuid, $2, $3, $4)",
            params_of(actor.id, actor.username, std::move(action), std::move(target)));
    };

    // Outbound ask: stores the pending row; the pairing loop dials until approved/denied. One
    // ask at a time — if the peer already asked us, their prompt is the only path.
    routes.add(
        http::verb::post, "/api/v1/admin/federation/request",
        [&pool, &fed, admin, audit](const request& req,
                                    const params&) -> http::net::awaitable<response> {
            const auto actor = co_await admin(req);
            const auto body = http::require_object(req);
            const auto* domain_v = body.if_contains("domain");
            const std::string domain{domain_v != nullptr && domain_v->is_string()
                                         ? std::string{domain_v->get_string()}
                                         : std::string{}};
            if (domain.empty() || domain == fed.domain() || !plausible_domain(domain)) {
                throw http::http_error{http::status::bad_request, "Invalid request", "bad domain"};
            }
            auto existing = co_await pool.query("SELECT outbound::int::text FROM "
                                                "federation_pair_requests "
                                                "WHERE domain = $1 AND state = 'pending'",
                                                {domain});
            if (!existing.rows.empty() && *existing.rows[0].cells[0] == "0") {
                throw http::http_error{http::status::conflict, "Already asked",
                                       domain +
                                           " already asked to pair — approve or deny their request "
                                           "instead of asking back"};
            }
            // A fresh ask starts keyless: a key on the row belongs to the peer's ask, and a
            // stale one must never look like their answer.
            co_await pool.query("INSERT INTO federation_pair_requests "
                                "(domain, state, outbound) VALUES ($1, 'pending', true) "
                                "ON CONFLICT (domain) DO UPDATE SET state = 'pending', "
                                "outbound = true, public_key = NULL, fingerprint = NULL, "
                                "requested_at = now()",
                                {domain});
            co_await audit(actor, "admin.federation.request", domain);
            co_return http::make_json(http::status::ok, json::object{{"state", "pending"}});
        });

    routes.add(http::verb::get, "/api/v1/admin/federation/requests",
               [&pool, admin](const request& req, const params&) -> http::net::awaitable<response> {
                   (void)co_await admin(req);
                   auto rows = co_await pool.query(
                       "SELECT id::text, domain, fingerprint, state, requested_at::text, "
                       "outbound::int::text, public_key IS NOT NULL AS has_key "
                       "FROM federation_pair_requests ORDER BY requested_at DESC");
                   json::array out;
                   for (const auto& r : rows.rows) {
                       out.push_back(json::object{{"id", *r.cells[0]},
                                                  {"domain", *r.cells[1]},
                                                  {"fingerprint", r.cells[2].value_or("")},
                                                  {"state", *r.cells[3]},
                                                  {"requested_at", *r.cells[4]},
                                                  {"outbound", *r.cells[5] == "1"},
                                                  {"has_key", *r.cells[6] == "t"}});
                   }
                   co_return http::make_json(http::status::ok,
                                             json::object{{"requests", std::move(out)}});
               });

    routes.add(
        http::verb::post, "/api/v1/admin/federation/requests/{id}/approve",
        [&pool, &fed, admin, audit](const request& req,
                                    const params& p) -> http::net::awaitable<response> {
            const auto actor = co_await admin(req);
            auto rows =
                co_await pool.query("SELECT domain, public_key FROM federation_pair_requests "
                                    "WHERE id = $1::uuid",
                                    {std::string{p.at("id")}});
            if (rows.rows.empty()) {
                throw http::http_error{http::status::not_found, "Request not found"};
            }
            const std::string domain{*rows.rows[0].cells[0]};
            const std::string public_key{rows.rows[0].cells[1].value_or("")};
            if (public_key.empty()) {
                throw http::http_error{http::status::bad_request, "Request has no key",
                                       "outbound requests cannot be approved before the peer "
                                       "has delivered its key"};
            }
            // Roles are complementary by construction: the same domain-name
            // tie-break runs on both sides (smaller domain dials).
            const std::string pair_role = fed.domain() < domain ? "client" : "server";
            const friend_pin pin{.domain = domain,
                                 .pair = pair_role,
                                 .mode = "paired",
                                 .public_key_b64 = public_key,
                                 .fingerprint = peer_fingerprint(public_key)};
            co_await pool.query("INSERT INTO federation_peers (domain, public_key, pair, mode) "
                                "VALUES ($1, $2, $3, 'paired') "
                                "ON CONFLICT (domain) DO UPDATE SET public_key = $2, pair = $3, "
                                "mode = 'paired', updated_at = now()",
                                {domain, public_key, pair_role});
            fed.pin_peer(pin);
            // The row must leave the pending list, or the approver's card
            // keeps offering Approve/Deny for a peer that is already paired.
            co_await pool.query("UPDATE federation_pair_requests SET state = 'approved' "
                                "WHERE id = $1::uuid",
                                {std::string{p.at("id")}});
            co_await audit(actor, "admin.federation.approve", domain);
            co_return http::make_json(
                http::status::ok,
                json::object{{"ok", true}, {"domain", domain}, {"pair", pair_role}});
        });

    // Deny doubles as cancel: an outbound ask must withdraw on the peer or their card keeps an
    // approvable request we took back; an inbound deny is answered by their status poll.
    routes.add(http::verb::post, "/api/v1/admin/federation/requests/{id}/deny",
               [&pool, &fed, admin, audit](const request& req,
                                           const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await admin(req);
                   auto rows = co_await pool.query(
                       "SELECT domain, outbound::int::text FROM federation_pair_requests "
                       "WHERE id = $1::uuid",
                       {std::string{p.at("id")}});
                   if (rows.rows.empty()) {
                       throw http::http_error{http::status::not_found, "Request not found"};
                   }
                   const std::string domain{*rows.rows[0].cells[0]};
                   const bool outbound{*rows.rows[0].cells[1] == "1"};
                   co_await pool.query("UPDATE federation_pair_requests SET state = 'denied' "
                                       "WHERE id = $1::uuid",
                                       {std::string{p.at("id")}});
                   if (outbound) {
                       const auto ex = co_await net::this_coro::executor;
                       try {
                           co_await pair_call(ex, fed, domain, "POST",
                                              "/federation/v1/pair/withdraw",
                                              json::object{{"domain", fed.domain()},
                                                           {"public_key", fed.public_key_b64()}});
                       } catch (const std::exception& err) {
                           // Unreachable peer: their admin can still deny the
                           // ask on their side.
                           spdlog::info("withdraw notice to {} failed: {}", domain, err.what());
                       }
                   }
                   if (const auto peer = fed.friend_by_domain(domain); peer.has_value()) {
                       // Denying a row whose pairing already went through is a revoke in
                       // disguise: sever here too, or the peer stays pinned against our 401s
                       // (and us against theirs) — a half-dead pair nobody's card explains.
                       const auto ex = co_await net::this_coro::executor;
                       try {
                           co_await call(ex, fed, *peer, "POST", "/federation/v1/pair/revoke");
                       } catch (const std::exception& err) {
                           spdlog::info("revocation notice to {} failed: {}", domain, err.what());
                       }
                       co_await revoke_peer(pool, fed, domain);
                   }
                   co_await audit(actor, "admin.federation.deny", std::string{p.at("id")});
                   co_return http::make_json(http::status::ok, json::object{{"ok", true}});
               });

    routes.add(
        http::verb::get, "/api/v1/admin/federation/peers",
        [&pool, &fed, admin](const request& req, const params&) -> http::net::awaitable<response> {
            (void)co_await admin(req);
            auto rows = co_await pool.query(
                "SELECT domain, pair, mode, public_key, created_at::text FROM federation_peers "
                "ORDER BY mode DESC, domain");
            json::array out;
            for (const auto& r : rows.rows) {
                out.push_back(json::object{{"domain", *r.cells[0]},
                                           {"pair", *r.cells[1]},
                                           {"mode", *r.cells[2]},
                                           {"fingerprint", peer_fingerprint(*r.cells[3])},
                                           {"created_at", *r.cells[4]}});
            }
            co_return http::make_json(http::status::ok,
                                      json::object{{"domain", fed.domain()},
                                                   {"fingerprint", fed.fingerprint()},
                                                   {"peers", std::move(out)}});
        });

    // Promote a TOFU pin to a pairing — the admin's trust act for a server a user already
    // befriended across; space sharing rides both sides, so the peer's admin promotes too.
    routes.add(http::verb::post, "/api/v1/admin/federation/peers/{domain}/pair",
               [&pool, &fed, admin, audit](const request& req,
                                           const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await admin(req);
                   const std::string domain{std::string{p.at("domain")}};
                   auto rows = co_await pool.query(
                       "UPDATE federation_peers SET mode = 'paired', updated_at = now() "
                       "WHERE domain = $1 RETURNING public_key, pair",
                       params_of(domain));
                   if (rows.rows.empty()) {
                       throw http::http_error{http::status::not_found, "Peer not found",
                                              "no pinned peer for " + domain};
                   }
                   fed.pin_peer(
                       friend_pin{.domain = domain,
                                  .pair = *rows.rows[0].cells[1],
                                  .mode = "paired",
                                  .public_key_b64 = *rows.rows[0].cells[0],
                                  .fingerprint = peer_fingerprint(*rows.rows[0].cells[0])});
                   co_await audit(actor, "admin.federation.pair", domain);
                   co_return http::make_json(http::status::ok,
                                             json::object{{"ok", true}, {"domain", domain}});
               });

    // Revoke: unpin, drop the row, prune the domain's shadows/mirrors/grants. The peer gets a
    // signed notice first (best-effort: unreachable peers stay paired until their admin revokes).
    routes.add(http::verb::delete_, "/api/v1/admin/federation/peers/{domain}",
               [&pool, &fed, admin, audit](const request& req,
                                           const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await admin(req);
                   const std::string domain{std::string{p.at("domain")}};
                   if (const auto peer = fed.friend_by_domain(domain); peer.has_value()) {
                       const auto ex = co_await net::this_coro::executor;
                       try {
                           co_await call(ex, fed, *peer, "POST", "/federation/v1/pair/revoke");
                       } catch (const std::exception& err) {
                           spdlog::info("revocation notice to {} failed: {}", domain, err.what());
                       }
                   }
                   const auto pruned = co_await revoke_peer(pool, fed, domain);
                   co_await audit(actor, "admin.federation.revoke", domain);
                   co_return http::make_json(http::status::ok,
                                             json::object{{"ok", true}, {"pruned", pruned}});
               });
}

// ---- pairing loop (requester side) ----------------------------------------------

// Polls each pending outbound pair request until approved: pins the peer from the payload's
// public key. 15 s cadence — approvals are human, but a slow poll looks stuck. Never throws.
net::awaitable<void> pairing_loop(net::io_context& io, instance& fed, db::pool& pool,
                                  std::shared_ptr<net::steady_timer> clock) {
    for (;;) {
        clock->expires_after(std::chrono::seconds{15});
        boost::system::error_code wait_ec;
        co_await clock->async_wait(net::redirect_error(net::use_awaitable, wait_ec));
        if (wait_ec == net::error::operation_aborted) {
            co_return;
        }
        try {
            auto pending =
                co_await pool.query("SELECT id::text, domain FROM federation_pair_requests "
                                    "WHERE state = 'pending' AND outbound ORDER BY requested_at");
            for (const auto& row : pending.rows) {
                const std::string id{*row.cells[0]};
                const std::string domain{*row.cells[1]};
                // POST pair/request first (idempotent upsert on the peer),
                // then poll the status until approved.
                co_await pair_call(io.get_executor(), fed, domain, "POST",
                                   "/federation/v1/pair/request",
                                   http::json::object{{"domain", fed.domain()},
                                                      {"public_key", fed.public_key_b64()}});
                const auto answer = co_await pair_call(io.get_executor(), fed, domain, "GET",
                                                       "/federation/v1/pair/status");
                const auto& obj = answer.as_object();
                const auto* state = obj.if_contains("state");
                if (state == nullptr || state->as_string() != "approved") {
                    // A denied answer retires our ask for good — the card
                    // must stop saying "waiting for their admin".
                    if (state != nullptr && state->as_string() == "denied") {
                        co_await pool.query("UPDATE federation_pair_requests SET state = 'denied' "
                                            "WHERE id = $1",
                                            {id});
                    }
                    continue;
                }
                const std::string peer_key{std::string{obj.at("public_key").as_string()}};
                // Roles are complementary by construction: the same
                // domain-name tie-break runs on both sides (smaller dials).
                const std::string pair_role = fed.domain() < domain ? "client" : "server";
                co_await pool.query("INSERT INTO federation_peers (domain, public_key, pair, mode) "
                                    "VALUES ($1, $2, $3, 'paired') "
                                    // The peer may already be pinned with the tie-broken role:
                                    // keep it; approval promotes a TOFU pin to a full pairing.
                                    "ON CONFLICT (domain) DO UPDATE SET public_key = $2, "
                                    "pair = federation_peers.pair, mode = 'paired', "
                                    "updated_at = now()",
                                    {domain, peer_key, pair_role});
                // The running instance must trust the peer NOW: without this pin the
                // poll-approved side rejects every signed peer request until restart.
                fed.pin_peer(friend_pin{.domain = domain,
                                        .pair = pair_role,
                                        .mode = "paired",
                                        .public_key_b64 = peer_key,
                                        .fingerprint = peer_fingerprint(peer_key)});
                co_await pool.query("UPDATE federation_pair_requests SET state = 'approved' "
                                    "WHERE id = $1",
                                    {id});
                spdlog::info("federation peer {} approved", domain);
            }
        } catch (const std::exception& err) {
            spdlog::info("pairing poll: {}", err.what());
        }
    }
}

net::awaitable<void> client_loop(net::io_context& io, instance& fed, db::pool& pool,
                                 std::shared_ptr<net::steady_timer> clock) {
    auto backoff = std::chrono::seconds{3};
    // Per-friend pull pacing: a pair with nothing to exchange needs no round
    // trip every tick — a quiet friend is polled at most every 15 s.
    std::map<std::string, std::chrono::steady_clock::time_point> last_pull;
    const auto pull_due = [&last_pull](const std::string& domain) {
        const auto it = last_pull.find(domain);
        return it == last_pull.end() ||
               std::chrono::steady_clock::now() - it->second >= std::chrono::seconds{15};
    };
    for (;;) {
        clock->expires_after(backoff);
        boost::system::error_code wait_ec;
        co_await clock->async_wait(net::redirect_error(net::use_awaitable, wait_ec));
        if (wait_ec == net::error::operation_aborted) {
            // Shutdown cancels the clock through fed.shutdown(); a plain
            // cancel is kick() waking the loop so fresh outbox rows (call
            // signaling) ship without waiting out the poll.
            if (fed.stopping()) {
                co_return;
            }
            backoff = std::chrono::seconds{3};
            continue;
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
                const bool pushed = !pending.rows.empty();
                if (pushed) {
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
                } else if (!pull_due(friend_.domain)) {
                    // Nothing delivered and the periodic pull is not due: skip the
                    // round trip — the prune is pointless below an unchanged cursor.
                    continue;
                }
                if (pushed) {
                    // Ingest applied them durably; a server-pair friend never pulls
                    // our outbox, so prune the rows we just delivered.
                    co_await pool.query(
                        "DELETE FROM federation_outbox WHERE domain = $1 AND seq <= $2",
                        params_of(friend_.domain, std::to_string(push_cursor)));
                }
                // 2. Pull the friend's outbox and apply it here: right after a
                // push (their reply starts there) or on the slow quiet cadence.
                const auto updates =
                    co_await call(io.get_executor(), fed, friend_, "GET",
                                  "/federation/v1/updates?after=" + std::to_string(pull_cursor));
                last_pull[friend_.domain] = std::chrono::steady_clock::now();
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
                // Friend down or wire flaky: back off and keep the other
                // pairs ticking — one dead pair must not starve the rest.
                ok = false;
                spdlog::warn("federation: {} failed: {}", friend_.domain, err.what());
                continue;
            }
        }
        backoff = ok ? std::chrono::seconds{3} : std::min(backoff * 2, std::chrono::seconds{30});
    }
}

} // namespace ether::fed
