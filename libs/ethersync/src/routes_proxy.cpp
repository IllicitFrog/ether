// Cross-federation space proxy: peer-origin space requests forward over the signed channel
// as the user's shadow session; the origin enforces access (gate runs after password guard).
#include "repo_shared.hpp"
#include "routes_detail.hpp"

#include <chrono>
#include <mutex>
#include <optional>
#include <string>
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

// Credential query parameters must never reach the peer: the user already
// authenticated here and the relay carries its own shadow session in the
// Authorization header, so a forwarded ?token= would hand the origin server
// (and every proxy log along the way) a reusable credential for THIS server.
std::string strip_auth_query(const std::string& target) {
    const auto question = target.find('?');
    if (question == std::string::npos) {
        return target;
    }
    const std::string path = target.substr(0, question);
    std::string kept;
    std::size_t start = question + 1;
    while (start < target.size()) {
        const auto amp = target.find('&', start);
        const std::string pair =
            target.substr(start, amp == std::string::npos ? std::string::npos : amp - start);
        if (const auto eq = pair.find('=');
            pair.substr(0, eq) != "token" && pair.substr(0, eq) != "access_token") {
            if (!kept.empty()) {
                kept += '&';
            }
            kept += pair;
        }
        if (amp == std::string::npos) {
            break;
        }
        start = amp + 1;
    }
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
        const std::string target{req.target()};
        // Websocket upgrades and the auth surface never proxy.
        if (!target.starts_with("/api/v1/") || target.starts_with("/api/v1/events") ||
            target.starts_with("/api/v1/auth")) {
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
        if (!actor.has_value()) {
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

        // Download relay: chunk-list first, then per-chunk streaming. Matched on the PATH —
        // streamed bodies sign empty, so a verbatim forward would fail the body-hash signature.
        const std::string target_path = target.substr(0, target.find('?'));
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
        const std::string forward_target = strip_auth_query(target);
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
