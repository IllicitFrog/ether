// Cross-federation space proxy: peer-origin space requests forward over the signed channel
// as the user's shadow session; the origin enforces access (gate runs after password guard).
#include "repo_shared.hpp"
#include "routes_detail.hpp"

#include <chrono>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <boost/url.hpp>
#include <ether/auth/http.hpp>
#include <ether/auth/sessions.hpp>
#include <ether/http/problem.hpp>
#include <spdlog/spdlog.h>

namespace ether::sync {

namespace http = ether::http;
namespace fed = ether::fed;

namespace {

// Cached shadow sessions per (acting user, origin domain) — a per-domain key alone would hand
// one user's session to another. Server-held tokens; refreshed at half-life, re-minted on 401.
std::mutex session_mu;
std::map<std::pair<std::string, std::string>,
         std::pair<std::string, std::chrono::steady_clock::time_point>>
    session_cache;

// Percent-encodes a decoded query key/value: keep the RFC 3986 unreserved
// set verbatim, escape everything else so a rebuilt query stays unambiguous.
std::string percent_encode_query(std::string_view text) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(text.size());
    for (const char c : text) {
        const bool verbatim = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                              (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '~' ||
                              c == '-';
        if (verbatim) {
            out += c;
        } else {
            const auto uc = static_cast<unsigned char>(c);
            out += '%';
            out += kHex[uc >> 4];
            out += kHex[uc & 0x0f];
        }
    }
    return out;
}

// The relay authenticates via its own shadow session: a forwarded
// ?token= would leak a reusable credential for THIS server to the peer.
// Decoded parsing (not string splitting) is what kills encodings: "?%74oken="
// would slip a raw-prefix compare and still arrive as token= at the peer.
std::string strip_auth_query(const std::string& target) {
    const auto parsed = boost::urls::parse_origin_form(target);
    if (!parsed.has_value()) {
        return target;
    }
    std::string kept;
    for (const auto& param : parsed->params()) {
        if (param.key == "token" || param.key == "access_token") {
            continue;
        }
        if (!kept.empty()) {
            kept += '&';
        }
        kept += percent_encode_query(param.key);
        if (param.has_value) {
            kept += '=';
            kept += percent_encode_query(param.value);
        }
    }
    const std::string path{parsed->path()};
    return kept.empty() ? path : path + '?' + kept;
}

net::awaitable<std::string> origin_session(net::any_io_executor ex, fed::instance* fed,
                                           const fed::friend_pin& peer, const auth::user& actor) {
    const std::pair key{actor.id, peer.domain};
    {
        const std::lock_guard lock{session_mu};
        if (auto it = session_cache.find(key); it != session_cache.end()) {
            auto& [token, refresh_at] = it->second;
            if (std::chrono::steady_clock::now() < refresh_at) {
                co_return token;
            }
        }
    }
    const std::string principal = actor.username + "@" + fed->domain();
    const std::string body = json::serialize(json::object{{"principal", principal}});
    const auto minted = co_await fed::call(ex, *fed, peer, "POST", "/federation/v1/space-session",
                                           json::parse(body));
    const std::string token{std::string{minted.at("token").as_string()}};
    {
        const std::lock_guard lock{session_mu};
        // Refresh at half-life: the origin's TTL is one hour.
        session_cache[key] = {token, std::chrono::steady_clock::now() + std::chrono::minutes{30}};
    }
    co_return token;
}

// Which space a request operates on: the {sid} segment, or the X-Ether-Space header / ?space=
// query for node-scoped routes. A client hint only — the origin's grants do the authorizing.
std::optional<std::string> space_of(const request& req) {
    const auto parsed = boost::urls::parse_origin_form(req.target());
    if (!parsed.has_value()) {
        return std::nullopt;
    }
    std::vector<std::string> segments;
    std::string path{parsed->path()};
    std::size_t i = 0;
    while (i < path.size()) {
        while (i < path.size() && path[i] == '/') {
            ++i;
        }
        std::size_t j = i;
        while (j < path.size() && path[j] != '/') {
            ++j;
        }
        if (j > i) {
            segments.emplace_back(path.substr(i, j - i));
        }
        i = j;
    }
    // Segment layout: [0]=api [1]=v1 [2]=spaces|nodes|chunks|office [3]=id...
    const bool api_v1 = segments.size() >= 3 && segments[0] == "api" && segments[1] == "v1";
    if (api_v1 && segments[2] == "spaces") {
        // /api/v1/spaces (the list) and /spaces/order never proxy (owner-side); every
        // {sid}-scoped path does — a remote space is never owned locally.
        if (segments.size() == 4 && segments[3] == "order") {
            return std::nullopt;
        }
        if (segments.size() >= 4) {
            return segments[3];
        }
        return std::nullopt;
    }
    const bool node_scoped =
        api_v1 && segments.size() >= 3 &&
        (segments[2] == "nodes" || segments[2] == "chunks" || segments[2] == "office");
    if (node_scoped) {
        // Media elements cannot send headers; ?space= carries the hint.
        const std::string_view header{req["X-Ether-Space"]};
        if (!header.empty()) {
            return std::string{header};
        }
        for (const auto& param : parsed->params()) {
            if (param.key == "space" && !param.value.empty()) {
                return std::string{param.value.begin(), param.value.end()};
            }
        }
    }
    return std::nullopt;
}

http::response passthrough(const fed::federation_response& upstream) {
    http::response res{static_cast<http::status>(upstream.status), 11};
    res.set(boost::beast::http::field::content_type, upstream.content_type);
    res.body() = upstream.body;
    res.prepare_payload();
    return res;
}

// Streams a remote file to the SPA: the origin hands over the current version's chunk hashes
// and the relay pulls them one at a time, so a multi-gigabyte file never buffers whole.
struct remote_chunk_source : http::body_source {
    net::any_io_executor ex;
    fed::instance* fed = nullptr;
    fed::friend_pin peer;
    auth::user actor;
    std::string session;
    std::vector<std::string> hashes;
    std::size_t index = 0;

    net::awaitable<std::optional<std::vector<std::byte>>> next() override {
        if (index >= hashes.size()) {
            co_return std::nullopt;
        }
        const std::string chunk_target = "/api/v1/chunks/" + hashes[index++];
        const auto auth = [&] {
            return std::vector<std::pair<std::string, std::string>>{
                {"Authorization", "Bearer " + session}};
        };
        auto chunk = co_await fed::raw_call(ex, *fed, peer, "GET", chunk_target, "", auth());
        if (chunk.status == 401) {
            // A long download outlives the origin's one-hour session TTL:
            // re-mint once and retry before giving up on the transfer.
            {
                const std::lock_guard lock{session_mu};
                session_cache.erase(std::pair{actor.id, peer.domain});
            }
            session = co_await origin_session(ex, fed, peer, actor);
            chunk = co_await fed::raw_call(ex, *fed, peer, "GET", chunk_target, "", auth());
        }
        if (chunk.status != 200) {
            // The head is already written; an aborted (truncated) transfer
            // beats serving the origin's error body as file bytes.
            throw http::http_error{http::status::bad_gateway, "Origin chunk fetch failed"};
        }
        co_return std::vector<std::byte>{
            reinterpret_cast<const std::byte*>(chunk.body.data()),
            reinterpret_cast<const std::byte*>(chunk.body.data() + chunk.body.size())};
    }
};

} // namespace

http::router::guard federation_proxy_gate(db::pool* pool, fed::instance* fed) {
    return [pool, fed](const request& req) -> net::awaitable<std::optional<http::response>> {
        if (fed == nullptr || fed->domain().empty()) {
            co_return std::nullopt;
        }
        // Match on the path the ROUTER sees: raw-target checks would let "//api/v1/auth"
        // or %-encoded spellings slip past these exclusions and still route locally.
        const std::string target_path = http::router::normalized_path(req);
        // Websocket upgrades and the auth surface never proxy.
        if (!target_path.starts_with("/api/v1/") || target_path.starts_with("/api/v1/events") ||
            target_path.starts_with("/api/v1/auth")) {
            co_return std::nullopt;
        }
        // Bearer header first (the SPA's normal auth); ?token= as the media fallback. The
        // space hint comes first: no hint = local-space request, no session resolve.
        const auto sid = space_of(req);
        if (!sid.has_value()) {
            co_return std::nullopt;
        }
        const auto token =
            auth::bearer_token(req).has_value() ? auth::bearer_token(req) : auth::query_token(req);
        if (!token.has_value()) {
            co_return std::nullopt;
        }
        const auto actor = co_await auth::resolve_session(*pool, *token);
        if (!actor.has_value() || actor->must_change_password) {
            // Forced rotation falls through here: the central REST gate 403s
            // the request locally, and the proxy must not launder it out.
            co_return std::nullopt;
        }
        auto rows = co_await pool->query("SELECT origin_domain, role FROM federation_space_access "
                                         "WHERE user_id = $1::uuid AND origin_space_id = $2::uuid",
                                         params_of(actor->id, *sid));
        if (rows.rows.empty()) {
            co_return std::nullopt; // a local space — handled by the local routes
        }
        const std::string origin_domain{*rows.rows[0].cells[0]};
        const auto peer = fed->friend_by_domain(origin_domain);
        if (!peer.has_value()) {
            // The pairing is gone but the registry row lingers until a
            // re-pair: surfacing unavailable beats a wrong 404.
            co_return http::make_json(
                http::status::service_unavailable,
                json::object{{"title", "Origin unavailable"},
                             {"detail", "federation with " + origin_domain + " is not active"},
                             {"status", 503}});
        }

        const auto ex = co_await net::this_coro::executor;
        const std::string session = co_await origin_session(ex, fed, *peer, *actor);
        const std::vector<std::pair<std::string, std::string>> auth_header{
            {"Authorization", "Bearer " + session}};

        // Download relay: chunk-list first, then per-chunk streaming. Matched on the
        // NORMALIZED path — a query or %-encoded suffix must not sneak in (empty sigs).
        if (req.method() == boost::beast::http::verb::get && target_path.size() > 8 &&
            target_path.ends_with("/content")) {
            const std::string hashes_target =
                target_path.substr(0, target_path.size() - std::string{"/content"}.size()) +
                "/hashes";
            const auto list =
                co_await fed::raw_call(ex, *fed, *peer, "GET", hashes_target, "", auth_header);
            if (list.status != 200) {
                co_return passthrough(
                    fed::federation_response{list.status, list.content_type, list.body});
            }
            std::vector<std::string> hashes;
            for (const auto& hash : json::parse(list.body).as_object().at("hashes").as_array()) {
                hashes.push_back(std::string{hash.as_string()});
            }
            auto source = std::make_unique<remote_chunk_source>();
            source->ex = ex;
            source->fed = fed;
            source->peer = *peer;
            source->actor = *actor;
            source->session = session;
            source->hashes = std::move(hashes);
            http::response_base head{http::status::ok, 11};
            head.set(boost::beast::http::field::content_type, "application/octet-stream");
            co_return http::response::streamed(std::move(head), std::move(source));
        }

        // Everything else: forward verbatim (minus credentials) and pass the
        // response through.
        const std::string forward_target = strip_auth_query(std::string{req.target()});
        auto upstream = co_await fed::raw_call(ex, *fed, *peer, req.method_string(), forward_target,
                                               req.body(), auth_header, 32 * 1024 * 1024);
        if (upstream.status == 401) {
            // Session expired mid-flight: re-mint once and retry.
            {
                const std::lock_guard lock{session_mu};
                session_cache.erase(std::pair{actor->id, origin_domain});
            }
            const std::string fresh = co_await origin_session(ex, fed, *peer, *actor);
            upstream = co_await fed::raw_call(ex, *fed, *peer, req.method_string(), forward_target,
                                              req.body(), {{"Authorization", "Bearer " + fresh}},
                                              32 * 1024 * 1024);
        }
        http::response res{static_cast<http::status>(upstream.status), 11};
        res.set(boost::beast::http::field::content_type, upstream.content_type);
        res.body() = std::move(upstream.body);
        res.prepare_payload();
        co_return std::optional<http::response>(std::move(res));
    };
}

} // namespace ether::sync
