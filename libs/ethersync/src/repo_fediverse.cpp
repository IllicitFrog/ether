// Fediverse citizen domain: one ActivityPub actor per user, admin-approved.
// Request creates the row with a fresh RSA keypair; approval flips state and
// is what makes the handle resolvable (WebFinger answers approved actors only).
//
// Transport rules from the design discussion: reads of public content are
// unsigned server fetches (the domain is the fingerprint, the user is not);
// writes are HTTP-signed with the actor's key; attachments are copies into
// the chunk store, never links into private spaces; nothing crosses into E2EE
// spaces. Remote failures are row state, not exceptions (feeds rules).
#include "ether/sync/httpsig.hpp"
#include "ether/sync/repo.hpp"
#include "ether/sync/scraper.hpp"
#include "repo_shared.hpp"

#include <ether/http/problem.hpp>

#include <boost/asio/experimental/awaitable_operators.hpp>
#include <boost/asio/experimental/channel.hpp>
#include <boost/json.hpp>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>

#include <array>
#include <chrono>
#include <ctime>
#include <format>
#include <functional>
#include <locale>
#include <map>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include <spdlog/spdlog.h>

namespace ether::sync {

namespace auth = ether::auth;
namespace db = ether::db;
namespace http = ether::http;
namespace json = boost::json;
namespace net = boost::asio;

namespace {

constexpr const char* kActorColumns =
    "a.id::text, a.user_id::text, COALESCE(u.username, ''), a.handle, a.state, a.note, "
    "a.requested_at::text";

// Inbound activities may be at most this stale — replaying an old signed
// inbox POST (or reading a captured one) must not re-process content.
constexpr auto kClockSkew = std::chrono::seconds{3600};
constexpr int kMaxDeliveryAttempts = 20;
constexpr std::size_t kMaxAttachmentsPerItem = 4;

fediverse_actor parse_actor_row(const db::row& row) {
    return fediverse_actor{.id = *row.cells[0],
                           .user_id = *row.cells[1],
                           .username = row.cells[2].value_or(""),
                           .handle = *row.cells[3],
                           .state = *row.cells[4],
                           .note = row.cells[5].value_or(""),
                           .requested_at = *row.cells[6]};
}

std::string actor_url_for(const fediverse_config& cfg, std::string_view username) {
    return "https://" + cfg.domain + "/users/" + std::string{username};
}

std::string followers_url_for(const fediverse_config& cfg, std::string_view username) {
    return actor_url_for(cfg, username) + "/followers";
}

std::string now_http_date() {
    const auto now = std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now());
    return std::format("{:%a, %d %b %Y %H:%M:%S} GMT", now);
}

// Minimal RFC 7231 reader ("Sun, 06 Nov 1994 08:49:37 GMT"); 0 on garbage.
// The parsed time is UTC: mktime would read it as local and skew the
// freshness window by the whole timezone offset (replay protection would
// reject every honest request from a server west of UTC).
std::int64_t parse_http_date(std::string_view text) {
    std::tm tm{};
    std::istringstream in{std::string{text}};
    in.imbue(std::locale::classic());
    in >> std::get_time(&tm, "%a, %d %b %Y %H:%M:%S");
    if (in.fail()) {
        return 0;
    }
#if defined(_WIN32)
    const auto tt = _mkgmtime(&tm);
#else
    const auto tt = timegm(&tm);
#endif
    return tt < 0 ? 0 : static_cast<std::int64_t>(tt);
}

std::string domain_of(std::string_view url) {
    const auto scheme = url.find("://");
    if (scheme == std::string_view::npos) {
        return {};
    }
    const auto start = scheme + 3;
    const auto end = url.find('/', start);
    std::string_view hostport =
        url.substr(start, end == std::string_view::npos ? std::string_view::npos : end - start);
    if (const auto colon = hostport.rfind(':'); colon != std::string_view::npos) {
        hostport = hostport.substr(0, colon);
    }
    return std::string{hostport};
}

const json::value& jfind(const json::object& obj, const char* key) {
    static const json::value null_value;
    const auto* v = obj.if_contains(key);
    return v != nullptr ? *v : null_value;
}

std::string jstring(const json::value& v) {
    return v.is_string() ? std::string{v.as_string()} : std::string{};
}

// The actor addressed by an activity, as a string: "actor" may be a bare URI
// or an embedded object (Lemmy style).
std::string activity_actor(const json::object& activity) {
    const auto& a = jfind(activity, "actor");
    if (a.is_string()) {
        return jstring(a);
    }
    if (a.is_object()) {
        return jstring(jfind(a.as_object(), "id"));
    }
    return {};
}

// True when the activity names our actor (or its followers collection) in
// to/cc, or mentions our handle in tag — otherwise it is not for us.
bool addressed_to_us(const json::object& activity, const std::string& our_actor,
                     const std::string& handle) {
    const std::string followers = our_actor + "/followers";
    const auto named = [&](const char* key) {
        const auto& field = jfind(activity, key);
        if (!field.is_array()) {
            return jstring(field) == our_actor || jstring(field) == followers;
        }
        for (const auto& entry : field.as_array()) {
            const std::string value = jstring(entry);
            if (value == our_actor || value == followers) {
                return true;
            }
        }
        return false;
    };
    if (named("to") || named("cc")) {
        return true;
    }
    const auto& tags = jfind(activity, "tag");
    if (tags.is_array()) {
        for (const auto& tag : tags.as_array()) {
            if (!tag.is_object()) {
                continue;
            }
            const std::string mention = jstring(jfind(tag.as_object(), "name"));
            if (mention == "@" + handle || mention == handle) {
                return true;
            }
        }
    }
    return false;
}

net::awaitable<bool> domain_blocked(db::pool& pool, std::string_view domain) {
    if (domain.empty()) {
        co_return false;
    }
    auto rows = co_await pool.query("SELECT 1 FROM fediverse_blocked_domains WHERE domain = $1",
                                    {std::string{domain}});
    co_return !rows.rows.empty();
}

// HMAC-SHA256 over one buffer (the media token is too small to need streaming).
std::string hmac_hex(std::string_view secret, std::string_view message) {
    unsigned char md[EVP_MAX_MD_SIZE];
    unsigned int len = 0;
    if (HMAC(EVP_sha256(), secret.data(), static_cast<int>(secret.size()),
             reinterpret_cast<const unsigned char*>(message.data()), message.size(), md,
             &len) == nullptr) {
        throw std::runtime_error{"HMAC-SHA256 failed"};
    }
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(len * 2);
    for (unsigned int i = 0; i < len; ++i) {
        out += kHex[md[i] >> 4];
        out += kHex[md[i] & 0x0f];
    }
    return out;
}

// Remote signer keys, cached by keyId so inbox POSTs do not re-fetch peers.
net::awaitable<std::string> remote_public_key(db::pool& pool, std::string_view key_id,
                                              std::string& why) {
    auto cached = co_await pool.query("SELECT public_key_pem FROM fediverse_remote_keys "
                                      "WHERE key_id = $1",
                                      {std::string{key_id}});
    if (!cached.rows.empty() && cached.rows[0].cells[0].has_value()) {
        co_return *cached.rows[0].cells[0];
    }
    std::string doc_url{key_id};
    if (const auto hash = doc_url.find('#'); hash != std::string::npos) {
        doc_url.resize(hash);
    }
    const auto doc = co_await fetch_activity_doc(doc_url, why);
    if (!doc.has_value() || doc->status != 200) {
        why = why.empty() ? "could not fetch the signer key" : why;
        co_return std::string{};
    }
    const auto parsed = json::parse(doc->body);
    if (!parsed.is_object()) {
        why = "signer document is not a JSON object";
        co_return std::string{};
    }
    const auto& obj = parsed.as_object();
    std::string pem;
    if (const auto* pk = obj.if_contains("publicKey"); pk != nullptr && pk->is_object()) {
        const auto* v = pk->as_object().if_contains("publicKeyPem");
        if (v != nullptr && v->is_string()) {
            pem = std::string{v->as_string()};
        }
    }
    if (pem.empty()) {
        why = "signer document carries no publicKeyPem";
        co_return std::string{};
    }
    co_await pool.query("INSERT INTO fediverse_remote_keys (key_id, public_key_pem) "
                        "VALUES ($1, $2) ON CONFLICT (key_id) DO UPDATE "
                        "SET public_key_pem = EXCLUDED.public_key_pem, fetched_at = now()",
                        {std::string{key_id}, pem});
    co_return pem;
}

net::awaitable<json::object> fetch_remote_actor_doc(const std::string& actor_url,
                                                    std::string& why) {
    const auto doc = co_await fetch_activity_doc(actor_url, why);
    if (!doc.has_value() || doc->status != 200) {
        why = why.empty() ? "actor document fetch failed" : why;
        co_return json::object{};
    }
    const auto parsed = json::parse(doc->body);
    if (!parsed.is_object()) {
        why = "actor document is not a JSON object";
        co_return json::object{};
    }
    co_return parsed.as_object();
}

net::awaitable<std::string> actor_private_key(db::pool& pool, std::string_view actor_id) {
    auto rows =
        co_await pool.query("SELECT private_key_pem FROM fediverse_actors WHERE id = $1::uuid",
                            {std::string{actor_id}});
    if (rows.rows.empty() || !rows.rows[0].cells[0].has_value()) {
        throw http::http_error{http::status::not_found, "Actor not found"};
    }
    co_return *rows.rows[0].cells[0];
}

// Delivers a signed activity to one inbox; returns true on 2xx.
net::awaitable<bool> deliver_activity(db::pool& pool, const fediverse_config& cfg,
                                      std::string_view actor_id, std::string_view username,
                                      std::string_view inbox, const json::object& activity,
                                      std::string& why) {
    const std::string private_pem = co_await actor_private_key(pool, actor_id);
    const std::string our_actor = actor_url_for(cfg, username);
    const std::string body = json::serialize(activity);
    const std::string host = domain_of(inbox);
    const auto path_at = inbox.find('/', inbox.find("://") + 3);
    const std::string target =
        path_at == std::string_view::npos ? "/" : std::string{inbox.substr(path_at)};
    const auto digest = httpsig::digest_header(body);
    const auto date = now_http_date();
    const auto signature = httpsig::sign_request("post", target, host, date, digest,
                                                 our_actor + "#main-key", private_pem);
    const auto answer = co_await post_signed_activity(
        std::string{inbox}, {{"Date", date}, {"Digest", digest}, {"Signature", signature}}, body,
        why);
    if (!answer.has_value()) {
        why = why.empty() ? "delivery failed" : why;
        co_return false;
    }
    if (answer->status < 200 || answer->status >= 300) {
        why = "the remote answered HTTP " + std::to_string(answer->status);
        co_return false;
    }
    co_return true;
}

std::string random_hex(std::size_t bytes) {
    std::vector<unsigned char> raw(bytes);
    if (RAND_bytes(raw.data(), static_cast<int>(raw.size())) != 1) {
        throw std::runtime_error{"RAND_bytes failed"};
    }
    static constexpr char kHex[] = "0123456789abcdef";
    std::string hex;
    hex.reserve(raw.size() * 2);
    for (const auto b : raw) {
        hex += kHex[b >> 4];
        hex += kHex[b & 0x0f];
    }
    return hex;
}

} // namespace

// ---- actor identity -------------------------------------------------------------

net::awaitable<fediverse_actor> request_fediverse_actor(db::pool& pool, const auth::user& actor,
                                                        std::string_view domain) {
    if (domain.empty()) {
        throw http::http_error{http::status::forbidden, "Fediverse is not enabled on this server"};
    }
    const auto existing = co_await fediverse_identity(pool, actor);
    if (existing.has_value()) {
        throw http::http_error{http::status::conflict, "Identity already requested"};
    }
    // Handle derives from the account name: usernames are validated
    // ([A-Za-z0-9._-]) at signup, so the handle is URL-safe as-is.
    const std::string handle = actor.username + "@" + std::string{domain};
    auto keys = httpsig::generate_actor_keypair();
    try {
        auto rows = co_await pool.query(
            "INSERT INTO fediverse_actors (user_id, handle, public_key_pem, private_key_pem) "
            "VALUES ($1::uuid, $2, $3, $4) "
            "RETURNING id::text, user_id::text, $5::text AS username, handle, state, "
            "''::text AS note, requested_at::text",
            {actor.id, handle, keys.public_pem, keys.private_pem, actor.username});
        co_return parse_actor_row(rows.rows[0]);
    } catch (const db::error& err) {
        if (err.sqlstate() == "23505") {
            throw http::http_error{http::status::conflict, "Handle already taken"};
        }
        throw;
    }
}

net::awaitable<std::optional<fediverse_actor>> fediverse_identity(db::pool& pool,
                                                                  const auth::user& actor) {
    auto rows =
        co_await pool.query(std::string{"SELECT "} + kActorColumns +
                                " FROM fediverse_actors a LEFT JOIN users u ON u.id = a.user_id "
                                "WHERE a.user_id = $1::uuid",
                            {actor.id});
    if (rows.rows.empty()) {
        co_return std::nullopt;
    }
    co_return parse_actor_row(rows.rows[0]);
}

net::awaitable<std::vector<fediverse_actor>> list_fediverse_actors(db::pool& pool,
                                                                   std::string_view state) {
    if (state != "pending" && state != "approved" && state != "rejected") {
        throw http::http_error{http::status::bad_request,
                               "state must be pending, approved or rejected"};
    }
    auto rows =
        co_await pool.query(std::string{"SELECT "} + kActorColumns +
                                " FROM fediverse_actors a LEFT JOIN users u ON u.id = a.user_id "
                                "WHERE a.state = $1 ORDER BY a.requested_at",
                            {std::string{state}});
    std::vector<fediverse_actor> out;
    out.reserve(rows.rows.size());
    for (const auto& row : rows.rows) {
        out.push_back(parse_actor_row(row));
    }
    co_return out;
}

net::awaitable<fediverse_actor> decide_fediverse_actor(db::pool& pool, std::string_view actor_id,
                                                       bool approve, std::string_view note) {
    if (note.size() > 500) {
        throw http::http_error{http::status::bad_request, "note must be at most 500 characters"};
    }
    auto rows = co_await pool.query(
        "UPDATE fediverse_actors SET state = $2, note = $3, decided_at = now() "
        "WHERE id = $1::uuid AND state = 'pending' "
        "RETURNING id::text, user_id::text, "
        "(SELECT username::text FROM users WHERE id = fediverse_actors.user_id) AS username, "
        "handle, state, note, requested_at::text",
        {std::string{actor_id}, approve ? "approved" : "rejected", std::string{note}});
    if (rows.rows.empty()) {
        auto exists = co_await pool.query("SELECT 1 FROM fediverse_actors WHERE id = $1::uuid",
                                          {std::string{actor_id}});
        if (exists.rows.empty()) {
            throw http::http_error{http::status::not_found, "Actor not found"};
        }
        throw http::http_error{http::status::conflict, "Actor already decided"};
    }
    co_return parse_actor_row(rows.rows[0]);
}

// ---- follows --------------------------------------------------------------------

// The media-token secret, generated once per instance (tokens are opaque 24h
// capabilities; rotating the setting just invalidates outstanding links).
net::awaitable<std::string> ensure_media_secret(db::pool& pool) {
    auto rows = co_await pool.query("SELECT value #>> '{}' FROM settings WHERE key = "
                                    "'fediverse_media_secret'");
    if (!rows.rows.empty() && rows.rows[0].cells[0].has_value()) {
        co_return *rows.rows[0].cells[0];
    }
    std::array<unsigned char, 24> raw{};
    if (RAND_bytes(raw.data(), static_cast<int>(raw.size())) != 1) {
        throw std::runtime_error{"RAND_bytes failed"};
    }
    static constexpr char kHex[] = "0123456789abcdef";
    std::string hex;
    hex.reserve(raw.size() * 2);
    for (const auto b : raw) {
        hex += kHex[b >> 4];
        hex += kHex[b & 0x0f];
    }
    co_await pool.query("INSERT INTO settings (key, value) VALUES ('fediverse_media_secret', "
                        "$1::jsonb) ON CONFLICT (key) DO UPDATE SET value = EXCLUDED.value",
                        {json::serialize(json::value{hex})});
    co_return hex;
}

net::awaitable<fediverse_remote_profile> resolve_remote_actor(std::string_view handle) {
    const auto at = handle.find('@');
    if (at == std::string_view::npos || at == 0 || at + 1 >= handle.size()) {
        throw http::http_error{http::status::bad_request, "handle must be user@domain"};
    }
    const std::string domain{handle.substr(at + 1)};
    std::string why;
    const auto jrd = co_await fetch_activity_doc(
        "https://" + domain + "/.well-known/webfinger?resource=acct:" + std::string{handle}, why);
    if (!jrd.has_value() || jrd->status != 200) {
        throw http::http_error{http::status::bad_request, "could not resolve " +
                                                              std::string{handle} +
                                                              (why.empty() ? "" : ": " + why)};
    }
    std::string actor_url;
    const auto parsed = json::parse(jrd->body);
    if (parsed.is_object()) {
        if (const auto* links = parsed.as_object().if_contains("links");
            links != nullptr && links->is_array()) {
            for (const auto& link : links->as_array()) {
                if (!link.is_object()) {
                    continue;
                }
                const auto& l = link.as_object();
                if (jstring(jfind(l, "rel")) == "self" &&
                    jstring(jfind(l, "type")).find("json") != std::string::npos &&
                    !jstring(jfind(l, "href")).empty()) {
                    actor_url = jstring(jfind(l, "href"));
                    break;
                }
            }
        }
    }
    if (actor_url.empty()) {
        throw http::http_error{http::status::bad_request,
                               "no self link for " + std::string{handle}};
    }
    const auto doc = co_await fetch_remote_actor_doc(actor_url, why);
    if (doc.empty()) {
        throw http::http_error{http::status::bad_request, "actor document failed for " +
                                                              std::string{handle} +
                                                              (why.empty() ? "" : ": " + why)};
    }
    std::string inbox = jstring(jfind(doc, "inbox"));
    if (const auto* endpoints = doc.if_contains("endpoints");
        endpoints != nullptr && endpoints->is_object()) {
        const auto shared = jstring(jfind(endpoints->as_object(), "sharedInbox"));
        if (!shared.empty()) {
            inbox = shared;
        }
    }
    if (inbox.empty()) {
        throw http::http_error{http::status::bad_request, "remote actor advertises no inbox"};
    }
    co_return fediverse_remote_profile{
        .url = actor_url, .inbox = inbox, .handle = std::string{handle}};
}

net::awaitable<fediverse_follow_row> follow_remote(db::pool& pool, store::store& storage,
                                                   const fediverse_actor& who,
                                                   const fediverse_config& cfg,
                                                   std::string_view handle) {
    (void)storage;
    if (who.state != "approved") {
        throw http::http_error{http::status::forbidden, "Identity is not approved yet"};
    }
    if (co_await domain_blocked(pool, domain_of(std::string{handle}))) {
        throw http::http_error{http::status::forbidden, "That domain is blocklisted"};
    }
    const auto remote = co_await resolve_remote_actor(handle);
    auto rows = co_await pool.query(
        "INSERT INTO fediverse_follows (actor_id, remote_actor, remote_handle, inbox) "
        "VALUES ($1::uuid, $2, $3, $4) "
        "ON CONFLICT (actor_id, remote_actor) DO UPDATE SET "
        "remote_handle = EXCLUDED.remote_handle, inbox = EXCLUDED.inbox, "
        "state = 'pending', last_error = '' "
        "RETURNING id::text, remote_actor, remote_handle, state, last_error",
        {who.id, remote.url, remote.handle, remote.inbox});
    const auto& r = rows.rows[0];
    fediverse_follow_row row{.id = *r.cells[0],
                             .remote_actor = *r.cells[1],
                             .remote_handle = *r.cells[2],
                             .state = *r.cells[3],
                             .last_error = *r.cells[4]};

    const std::string private_pem = co_await actor_private_key(pool, who.id);
    const std::string our_actor = actor_url_for(cfg, who.username);
    const json::object activity{{"@context", "https://www.w3.org/ns/activitystreams"},
                                {"id", our_actor + "#follows/" + row.id},
                                {"type", "Follow"},
                                {"actor", our_actor},
                                {"object", row.remote_actor}};
    std::string why;
    const bool delivered =
        co_await deliver_activity(pool, cfg, who.id, who.username, remote.inbox, activity, why);
    if (!delivered) {
        co_await pool.query("UPDATE fediverse_follows SET state = 'failed', last_error = $2 "
                            "WHERE id = $1::uuid",
                            {row.id, why});
        row.state = "failed";
        row.last_error = why;
    }
    co_return row;
}

net::awaitable<void> unfollow_remote(db::pool& pool, const fediverse_actor& who,
                                     const fediverse_config& cfg, std::string_view handle) {
    auto rows = co_await pool.query(
        "SELECT f.id::text, f.remote_actor, f.inbox, a.private_key_pem FROM fediverse_follows f "
        "JOIN fediverse_actors a ON a.id = f.actor_id "
        "WHERE f.actor_id = $1::uuid AND f.remote_handle = $2",
        {who.id, std::string{handle}});
    if (rows.rows.empty()) {
        co_return;
    }
    const std::string follow_id = *rows.rows[0].cells[0];
    const std::string remote_actor = *rows.rows[0].cells[1];
    const std::string inbox = *rows.rows[0].cells[2];
    const std::string private_pem = rows.rows[0].cells[3].value_or("");
    co_await pool.query("DELETE FROM fediverse_follows WHERE id = $1::uuid", {follow_id});
    if (inbox.empty() || private_pem.empty()) {
        co_return;
    }
    // Undo/Follow is best effort: a dead remote must not block the unfollow.
    try {
        const std::string our_actor = actor_url_for(cfg, who.username);
        const json::object undo{{"@context", "https://www.w3.org/ns/activitystreams"},
                                {"id", our_actor + "#undo/" + follow_id},
                                {"type", "Undo"},
                                {"actor", our_actor},
                                {"object", json::object{{"id", our_actor + "#follows/" + follow_id},
                                                        {"type", "Follow"},
                                                        {"actor", our_actor},
                                                        {"object", remote_actor}}}};
        std::string why;
        (void)co_await deliver_activity(pool, cfg, who.id, who.username, inbox, undo, why);
    } catch (const std::exception&) {
        // the row is gone either way; delivery is courtesy
    }
}

net::awaitable<std::vector<fediverse_follow_row>> list_follows(db::pool& pool,
                                                               const fediverse_actor& who) {
    auto rows = co_await pool.query(
        "SELECT id::text, remote_actor, remote_handle, state, last_error "
        "FROM fediverse_follows WHERE actor_id = $1::uuid ORDER BY created_at DESC",
        {who.id});
    std::vector<fediverse_follow_row> out;
    out.reserve(rows.rows.size());
    for (const auto& r : rows.rows) {
        out.push_back(fediverse_follow_row{.id = *r.cells[0],
                                           .remote_actor = *r.cells[1],
                                           .remote_handle = *r.cells[2],
                                           .state = *r.cells[3],
                                           .last_error = *r.cells[4]});
    }
    co_return out;
}

// ---- media cache ----------------------------------------------------------------

// Caches one remote media URI into the chunk store. v1 bounds one item at
// 64 MiB (buffered, then chunk-stored in one pass): images, shorts and most
// audio fit; a full-length film renders as an external link instead. The
// streaming cache (bounded producer/consumer) is the v2 upgrade path.
constexpr std::uint64_t kMaxCachedMediaBytes = 64ull * 1024 * 1024;

net::awaitable<std::string> cache_fediverse_media(db::pool& pool, store::store& storage,
                                                  const fediverse_actor& who, std::string_view uri,
                                                  std::string& why) {
    auto existing = co_await pool.query(
        "SELECT id::text FROM fediverse_media WHERE actor_id = $1::uuid AND remote_uri = $2",
        {who.id, std::string{uri}});
    if (!existing.rows.empty() && existing.rows[0].cells[0].has_value()) {
        co_return *existing.rows[0].cells[0];
    }
    if (co_await domain_blocked(pool, domain_of(std::string{uri}))) {
        throw http::http_error{http::status::forbidden, "That domain is blocklisted"};
    }
    std::string mime;
    std::vector<std::byte> bytes;
    const auto sink = [&](std::span<const std::byte> slice) -> net::awaitable<bool> {
        if (bytes.size() + slice.size() > kMaxCachedMediaBytes) {
            why = "media is larger than the 64 MiB cacheable limit";
            co_return false;
        }
        bytes.insert(bytes.end(), slice.begin(), slice.end());
        co_return true;
    };
    if (!co_await fetch_media_stream(std::string{uri}, mime, sink, why)) {
        throw http::http_error{http::status::bad_request, "could not fetch " + std::string{uri} +
                                                              (why.empty() ? "" : ": " + why)};
    }
    const auto result = co_await storage.put(bytes);
    json::array hashes;
    std::uint64_t total = 0;
    for (const auto& chunk : result.chunks) {
        hashes.push_back(json::value{chunk.hash_hex});
        total += chunk.plain_size;
    }
    auto inserted = co_await pool.query(
        "INSERT INTO fediverse_media (actor_id, remote_uri, mime, size, hashes) "
        "VALUES ($1::uuid, $2, $3, $4, $5::jsonb) "
        "ON CONFLICT (actor_id, remote_uri) DO UPDATE SET cached_at = now() "
        "RETURNING id::text",
        {who.id, std::string{uri}, mime, std::to_string(total), json::serialize(hashes)});
    co_return *inserted.rows[0].cells[0];
}

// ---- media tokens ---------------------------------------------------------------

std::string make_media_token(std::string_view secret, std::string_view media_id,
                             std::int64_t expires_epoch) {
    const std::string payload = std::format(R"({{"mid":"{}","exp":{}}})", media_id, expires_epoch);
    return hmac_hex(secret, payload) + "." + std::string{media_id} + "." +
           std::to_string(expires_epoch);
}

std::optional<std::string> verify_media_token(std::string_view secret, std::string_view token) {
    // token = hex-hmac "." media_id "." expiry
    const auto first = token.find('.');
    if (first == std::string_view::npos) {
        return std::nullopt;
    }
    const auto second = token.find('.', first + 1);
    if (second == std::string_view::npos) {
        return std::nullopt;
    }
    const std::string_view mac = token.substr(0, first);
    const std::string_view media_id = token.substr(first + 1, second - first - 1);
    const std::string_view expiry = token.substr(second + 1);
    if (media_id.empty() || expiry.empty()) {
        return std::nullopt;
    }
    std::int64_t exp = 0;
    try {
        exp = std::stoll(std::string{expiry});
    } catch (const std::exception&) {
        return std::nullopt;
    }
    // Rebuild the exact payload make_media_token signed — same json, same hmac.
    const std::string payload = std::format(R"({{"mid":"{}","exp":{}}})", media_id, exp);
    if (mac != hmac_hex(secret, payload)) {
        return std::nullopt;
    }
    const auto now = std::chrono::duration_cast<std::chrono::seconds>(
                         std::chrono::system_clock::now().time_since_epoch())
                         .count();
    if (exp < now) {
        return std::nullopt;
    }
    return std::string{media_id};
}

// ---- timeline -------------------------------------------------------------------

net::awaitable<std::vector<fediverse_timeline_item>>
list_fediverse_timeline(db::pool& pool, const auth::user& viewer, std::string_view before) {
    const auto secret = co_await ensure_media_secret(pool);
    const auto now_epoch = std::chrono::duration_cast<std::chrono::seconds>(
                               std::chrono::system_clock::now().time_since_epoch())
                               .count();
    auto rows = co_await pool.query(
        "SELECT i.id::text, i.actor_url, i.actor_handle, i.kind, i.content_html, "
        "COALESCE(i.published_at::text, ''), COALESCE(i.attachments::text, '[]'), "
        "EXISTS (SELECT 1 FROM fediverse_item_reads r WHERE r.item_id = i.id "
        "        AND r.user_id = $1::uuid)::int::text "
        "FROM fediverse_items i "
        "JOIN fediverse_actors a ON a.id = i.actor_id AND a.user_id = $1::uuid "
        "WHERE ($2::text = '' OR i.created_at < NULLIF($2, '')::timestamptz) "
        "ORDER BY i.created_at DESC LIMIT 50",
        {viewer.id, std::string{before}});
    std::vector<fediverse_timeline_item> out;
    out.reserve(rows.rows.size());
    for (const auto& r : rows.rows) {
        fediverse_timeline_item item{.id = *r.cells[0],
                                     .actor_url = *r.cells[1],
                                     .actor_handle = *r.cells[2],
                                     .kind = *r.cells[3],
                                     .content_html = *r.cells[4],
                                     .published_at = *r.cells[5],
                                     .read = *r.cells[7] == "1"};
        const auto attachments = json::parse(r.cells[6].value_or("[]"));
        if (attachments.is_array()) {
            for (const auto& m : attachments.as_array()) {
                if (!m.is_object()) {
                    continue;
                }
                const auto& mo = m.as_object();
                const auto* mid = mo.if_contains("media_id");
                if (mid == nullptr || !mid->is_string()) {
                    continue;
                }
                const std::string media_id{mid->as_string()};
                item.media.push_back(fediverse_media_ref{
                    .media_id = media_id,
                    .mime = jstring(jfind(mo, "mime")),
                    .size = static_cast<std::uint64_t>(mo.if_contains("size") != nullptr &&
                                                               mo.at("size").is_int64()
                                                           ? mo.at("size").as_int64()
                                                           : 0),
                    .playback_url =
                        "/media/" +
                        make_media_token(secret, media_id,
                                         now_epoch + static_cast<std::int64_t>(24 * 3600))});
            }
        }
        out.push_back(std::move(item));
    }
    co_return out;
}

net::awaitable<void> mark_fediverse_read(db::pool& pool, const auth::user& viewer,
                                         std::string_view item_id) {
    co_await pool.query("INSERT INTO fediverse_item_reads (user_id, item_id) "
                        "VALUES ($1::uuid, $2::uuid) ON CONFLICT DO NOTHING",
                        {viewer.id, std::string{item_id}});
}

// ---- compose and delivery -------------------------------------------------------

net::awaitable<std::string>
compose_fediverse_post(db::pool& pool, store::store&, const fediverse_actor& who,
                       const fediverse_config& cfg, const auth::user& author,
                       std::string_view content_html, const std::vector<std::string>& media_ids) {
    if (who.state != "approved" || who.user_id != author.id) {
        throw http::http_error{http::status::forbidden, "Identity is not approved"};
    }
    if (content_html.empty() && media_ids.empty()) {
        throw http::http_error{http::status::bad_request, "an empty post is not a post"};
    }
    // Attachments must reference this actor's cache — a foreign media id would
    // publish someone else's cached bytes under our handle.
    json::array attachments;
    for (const auto& media_id : media_ids) {
        auto rows = co_await pool.query(
            "SELECT mime, size FROM fediverse_media WHERE id = $1::uuid AND actor_id = $2::uuid",
            {media_id, who.id});
        if (rows.rows.empty()) {
            throw http::http_error{http::status::bad_request, "unknown attachment " + media_id};
        }
        attachments.push_back(
            json::object{{"media_id", media_id},
                         {"mime", rows.rows[0].cells[0].value_or("application/octet-stream")},
                         {"size", rows.rows[0].cells[1].has_value()
                                      ? json::value{std::stoll(*rows.rows[0].cells[1])}
                                      : json::value{0}}});
    }
    const std::string object_uri = actor_url_for(cfg, who.username) + "/statuses/" + random_hex(16);
    const auto post_rows = co_await pool.query(
        "INSERT INTO fediverse_posts (actor_id, object_uri, content_html, attachments, "
        "created_by) VALUES ($1::uuid, $2, $3, $4::jsonb, $5::uuid) RETURNING id::text",
        {who.id, object_uri, std::string{content_html}, json::serialize(attachments), author.id});
    const std::string post_id = *post_rows.rows[0].cells[0];
    // One delivery row per follower inbox: the loop signs and delivers.
    co_await pool.query(
        "INSERT INTO fediverse_deliveries (post_id, inbox, activity, next_attempt_at) "
        "SELECT $6::uuid, f.inbox, "
        "jsonb_build_object("
        "  '@context', 'https://www.w3.org/ns/activitystreams',"
        "  'id', $4::text || '#activity',"
        "  'type', 'Create',"
        "  'actor', $2::text,"
        "  'published', to_char(now() at time zone 'utc', 'YYYY-MM-DD\"T\"HH24:MI:SS\"Z\"'),"
        "  'to', jsonb_build_array('https://www.w3.org/ns/activitystreams#Public'),"
        "  'cc', jsonb_build_array($3::text),"
        "  'object', jsonb_build_object("
        "    'id', $4::text, 'type', 'Note', 'attributedTo', $2::text, 'content', $5::text,"
        "    'published', to_char(now() at time zone 'utc', 'YYYY-MM-DD\"T\"HH24:MI:SS\"Z\"'))"
        "), to_timestamp(0) "
        "FROM fediverse_followers f WHERE f.actor_id = $1::uuid",
        {who.id, actor_url_for(cfg, who.username), followers_url_for(cfg, who.username), object_uri,
         std::string{content_html}, post_id});
    co_return object_uri;
}

net::awaitable<int> deliver_pending_fediverse(db::pool& pool, const fediverse_config& cfg) {
    auto due =
        co_await pool.query("SELECT d.id::text, d.inbox, d.activity::text, d.attempts::text, "
                            "a.id::text, u.username, a.private_key_pem "
                            "FROM fediverse_deliveries d "
                            "JOIN fediverse_posts p ON p.id = d.post_id "
                            "JOIN fediverse_actors a ON a.id = p.actor_id AND a.state = 'approved' "
                            "JOIN users u ON u.id = a.user_id "
                            "WHERE d.delivered_at IS NULL AND d.next_attempt_at <= now() "
                            "AND d.attempts < $1 ORDER BY d.next_attempt_at LIMIT 20",
                            {std::to_string(kMaxDeliveryAttempts)});
    int delivered = 0;
    for (const auto& row : due.rows) {
        const std::string delivery_id = *row.cells[0];
        const std::string inbox = *row.cells[1];
        const std::string activity_text = *row.cells[2];
        const int attempts = std::stoi(*row.cells[3]);
        const std::string actor_id = *row.cells[4];
        const std::string username = *row.cells[5];
        const std::string private_pem = *row.cells[6];

        const std::string host = domain_of(inbox);
        const auto path_at = inbox.find('/', inbox.find("://") + 3);
        const std::string target = path_at == std::string::npos ? "/" : inbox.substr(path_at);
        const auto digest = httpsig::digest_header(activity_text);
        const auto date = now_http_date();
        const auto signature =
            httpsig::sign_request("post", target, host, date, digest,
                                  actor_url_for(cfg, username) + "#main-key", private_pem);
        std::string why;
        const auto answer = co_await post_signed_activity(
            inbox, {{"Date", date}, {"Digest", digest}, {"Signature", signature}}, activity_text,
            why);
        if (answer.has_value() && answer->status >= 200 && answer->status < 300) {
            co_await pool.query("UPDATE fediverse_deliveries SET delivered_at = now(), "
                                "attempts = attempts + 1 WHERE id = $1::uuid",
                                {delivery_id});
            ++delivered;
            continue;
        }
        const int next_attempts = attempts + 1;
        const int minutes = std::min(60, 1 << std::min(6, next_attempts));
        const std::string error = answer.has_value()
                                      ? "the remote answered HTTP " + std::to_string(answer->status)
                                      : (why.empty() ? "delivery failed" : why);
        co_await pool.query(
            "UPDATE fediverse_deliveries SET attempts = $2, next_attempt_at = now() "
            "+ ($3::int * interval '1 minute'), last_error = $4 WHERE id = $1::uuid",
            {delivery_id, std::to_string(next_attempts), std::to_string(minutes), error});
    }
    co_return delivered;
}

// ---- inbound --------------------------------------------------------------------

net::awaitable<void> process_inbox_activity(db::pool& pool, store::store& storage,
                                            const fediverse_actor& target,
                                            const fediverse_config& cfg, std::string_view body,
                                            const std::map<std::string, std::string>& headers,
                                            std::string_view path_with_query, std::string_view host,
                                            std::string_view source_addr) {
    (void)source_addr;
    if (target.state != "approved") {
        throw http::http_error{http::status::not_found, "Actor not found"};
    }
    // Replay window: a signed request older than an hour is stale, whatever
    // the signature says.
    const auto date_epoch =
        parse_http_date(headers.count("date") != 0 ? headers.at("date") : std::string{});
    const auto now_epoch = std::chrono::duration_cast<std::chrono::seconds>(
                               std::chrono::system_clock::now().time_since_epoch())
                               .count();
    if (date_epoch == 0 ||
        std::abs(now_epoch - date_epoch) >
            std::chrono::duration_cast<std::chrono::seconds>(kClockSkew).count()) {
        throw http::http_error{http::status::unauthorized, "Stale or missing Date header"};
    }

    const auto sig_it = headers.find("signature");
    if (sig_it == headers.end()) {
        throw http::http_error{http::status::unauthorized, "Missing Signature header"};
    }
    const std::string& signature_header = sig_it->second;
    const std::string needle = "keyId=\"";
    const auto key_start = signature_header.find(needle);
    if (key_start == std::string::npos) {
        throw http::http_error{http::status::unauthorized, "Signature carries no keyId"};
    }
    const auto key_value_start = key_start + needle.size();
    const auto key_end = signature_header.find('"', key_value_start);
    if (key_end == std::string::npos) {
        throw http::http_error{http::status::unauthorized, "Malformed Signature header"};
    }
    const std::string key_id = signature_header.substr(key_value_start, key_end - key_value_start);

    std::string why;
    const std::string pem = co_await remote_public_key(pool, key_id, why);
    if (pem.empty()) {
        throw http::http_error{http::status::unauthorized, "could not verify signature: " + why};
    }
    const std::string digest_header_value =
        headers.count("digest") != 0 ? headers.at("digest") : std::string{};
    if (!httpsig::verify_request(signature_header, "post", path_with_query, host,
                                 headers.count("date") != 0 ? headers.at("date") : std::string{},
                                 digest_header_value, body, pem)) {
        throw http::http_error{http::status::unauthorized, "Signature verification failed"};
    }

    const auto parsed = json::parse(body);
    if (!parsed.is_object()) {
        throw http::http_error{http::status::bad_request, "activity is not a JSON object"};
    }
    const auto& activity = parsed.as_object();
    const std::string type = jstring(jfind(activity, "type"));
    const std::string remote_actor = activity_actor(activity);
    const std::string our_actor = actor_url_for(cfg, target.username);
    if (co_await domain_blocked(pool, domain_of(remote_actor))) {
        // Blocklisted: drop silently — an error would only teach the spammer.
        spdlog::warn("fediverse: dropped activity from blocklisted domain {}",
                     domain_of(remote_actor));
        co_return;
    }

    if (type == "Follow") {
        const std::string object = jstring(jfind(activity, "object"));
        if (object != our_actor) {
            co_return; // not addressed to this actor: ignore quietly
        }
        const auto doc = co_await fetch_remote_actor_doc(remote_actor, why);
        std::string inbox = jstring(jfind(doc, "inbox"));
        if (const auto* endpoints = doc.if_contains("endpoints");
            endpoints != nullptr && endpoints->is_object()) {
            const auto shared = jstring(jfind(endpoints->as_object(), "sharedInbox"));
            if (!shared.empty()) {
                inbox = shared;
            }
        }
        if (inbox.empty()) {
            spdlog::warn("fediverse: follower {} advertises no inbox", remote_actor);
            co_return;
        }
        co_await pool.query(
            "INSERT INTO fediverse_followers (actor_id, remote_actor, remote_handle, inbox, "
            "follow_activity) VALUES ($1::uuid, $2, $3, $4, $5::jsonb) "
            "ON CONFLICT (actor_id, remote_actor) DO UPDATE SET inbox = EXCLUDED.inbox, "
            "follow_activity = EXCLUDED.follow_activity, created_at = now()",
            {target.id, remote_actor,
             jstring(jfind(doc, "preferredUsername")) + "@" + domain_of(remote_actor), inbox,
             json::serialize(json::value{activity})});
        // Accept embeds the follower's verbatim Follow (senders dedupe on its
        // own activity id).
        const json::object accept{{"@context", "https://www.w3.org/ns/activitystreams"},
                                  {"id", our_actor + "#accepts/" + random_hex(12)},
                                  {"type", "Accept"},
                                  {"actor", our_actor},
                                  {"object", json::value{activity}}};
        std::string accept_why;
        if (!co_await deliver_activity(pool, cfg, target.id, target.username, inbox, accept,
                                       accept_why)) {
            spdlog::warn("fediverse: Accept to {} failed: {}", inbox, accept_why);
        }
        co_return;
    }

    if (type == "Undo") {
        const auto& inner = jfind(activity, "object");
        if (inner.is_object() && jstring(jfind(inner.as_object(), "type")) == "Follow") {
            co_await pool.query("DELETE FROM fediverse_followers WHERE actor_id = $1::uuid "
                                "AND remote_actor = $2",
                                {target.id, activity_actor(inner.as_object())});
        }
        co_return;
    }

    if (type == "Accept") {
        // The Follow being accepted has actor = the FOLLOWER (us) and object
        // = the FOLLOWED (them) — our follows row is keyed by the object.
        const auto& inner = jfind(activity, "object");
        if (inner.is_object() && jstring(jfind(inner.as_object(), "type")) == "Follow") {
            const auto followed = jstring(jfind(inner.as_object(), "object"));
            co_await pool.query("UPDATE fediverse_follows SET state = 'accepted' "
                                "WHERE actor_id = $1::uuid AND remote_actor = $2",
                                {target.id, followed});
        }
        co_return;
    }

    // Content-shaped activities below share the addressed check: anything not
    // naming this actor is someone else's conversation.
    if (!addressed_to_us(activity, our_actor, target.handle)) {
        co_return;
    }

    if (type == "Create" || type == "Announce") {
        // The object may be embedded (Create, some Announces) or a bare URI
        // (PeerTube Announces) — resolve bare URIs once.
        json::object obj;
        const auto& object_value = jfind(activity, "object");
        if (object_value.is_object()) {
            obj = object_value.as_object();
        } else if (object_value.is_string()) {
            std::string fetch_why;
            const auto doc = co_await fetch_remote_actor_doc(jstring(object_value), fetch_why);
            if (doc.empty()) {
                spdlog::warn("fediverse: could not resolve announced object {}: {}",
                             jstring(object_value), fetch_why);
                co_return;
            }
            obj = doc;
        } else {
            co_return;
        }
        const std::string object_uri = jstring(jfind(obj, "id"));
        if (object_uri.empty()) {
            co_return;
        }
        // Cache attachments (bounded), building the item's media references.
        json::array media_refs;
        if (const auto* attachment = obj.if_contains("attachment");
            attachment != nullptr && attachment->is_array()) {
            int cached = 0;
            for (const auto& entry : attachment->as_array()) {
                if (cached >= kMaxAttachmentsPerItem) {
                    break;
                }
                if (!entry.is_object()) {
                    continue;
                }
                const auto& a = entry.as_object();
                std::string media_url = jstring(jfind(a, "url"));
                if (media_url.empty()) {
                    media_url = jstring(jfind(a, "href"));
                }
                if (media_url.empty()) {
                    continue;
                }
                const std::string media_mime = jstring(jfind(a, "mediaType"));
                try {
                    const std::string media_id =
                        co_await cache_fediverse_media(pool, storage, target, media_url, why);
                    media_refs.push_back(json::object{
                        {"media_id", media_id}, {"mime", media_mime}, {"remote_uri", media_url}});
                    ++cached;
                } catch (const std::exception& err) {
                    spdlog::warn("fediverse: attachment {} not cached: {}", media_url, err.what());
                }
            }
        }
        const std::string content = jstring(jfind(obj, "content")).empty()
                                        ? jstring(jfind(obj, "summary"))
                                        : jstring(jfind(obj, "content"));
        co_await pool.query(
            "INSERT INTO fediverse_items (actor_id, remote_uri, actor_url, actor_handle, kind, "
            "content_html, published_at, attachments) "
            "VALUES ($1::uuid, $2, $3, $4, $5, $6, "
            "COALESCE($7::timestamptz, now()), $8::jsonb) "
            "ON CONFLICT (remote_uri) DO NOTHING",
            {target.id, object_uri, activity_actor(activity),
             jstring(jfind(obj, "attributedTo")) + "@" + domain_of(activity_actor(activity)),
             type == "Announce" ? "announce" : "note", content, jstring(jfind(obj, "published")),
             json::serialize(media_refs)});
        co_return;
    }

    if (type == "Like") {
        const std::string object = jstring(jfind(activity, "object"));
        if (object.empty()) {
            co_return;
        }
        co_await pool.query(
            "INSERT INTO fediverse_items (actor_id, remote_uri, actor_url, actor_handle, kind, "
            "content_html, published_at, attachments) "
            "VALUES ($1::uuid, $2, $3, $4, 'like', '', "
            "COALESCE($5::timestamptz, now()), '[]'::jsonb) "
            "ON CONFLICT (remote_uri) DO NOTHING",
            {target.id, jstring(jfind(activity, "id")), remote_actor,
             jstring(jfind(activity, "actor")) + "@" + domain_of(remote_actor),
             jstring(jfind(activity, "published"))});
        co_return;
    }

    if (type == "Delete") {
        const std::string object = jstring(jfind(activity, "object"));
        if (object.empty()) {
            co_return;
        }
        co_await pool.query("DELETE FROM fediverse_items WHERE actor_id = $1::uuid "
                            "AND remote_uri = $2",
                            {target.id, object});
        co_await pool.query("UPDATE fediverse_posts SET deleted_at = now() "
                            "WHERE actor_id = $1::uuid AND object_uri = $2",
                            {target.id, object});
        co_return;
    }
}

// ---- cache cap ------------------------------------------------------------------

net::awaitable<void> evict_fediverse_cache(db::pool& pool, store::store& storage,
                                           std::string_view actor_id, std::uint64_t cap_bytes) {
    (void)storage;
    auto rows = co_await pool.query(
        "SELECT id::text, size::text FROM fediverse_media WHERE actor_id = $1::uuid "
        "ORDER BY cached_at DESC",
        {std::string{actor_id}});
    std::uint64_t total = 0;
    for (const auto& row : rows.rows) {
        if (row.cells[1].has_value()) {
            total += static_cast<std::uint64_t>(std::stoull(*row.cells[1]));
        }
    }
    if (total <= cap_bytes) {
        co_return;
    }
    // Oldest first: the cap keeps the newest media (the walk above is newest
    // first, so eviction walks from the back).
    for (std::size_t i = rows.rows.size(); i-- > 0;) {
        if (total <= cap_bytes) {
            break;
        }
        const auto& row = rows.rows[i];
        if (!row.cells[1].has_value()) {
            continue;
        }
        total -= static_cast<std::uint64_t>(std::stoull(*row.cells[1]));
        co_await pool.query("DELETE FROM fediverse_media WHERE id = $1::uuid",
                            {row.cells[0].value_or("")});
    }
}

} // namespace ether::sync
