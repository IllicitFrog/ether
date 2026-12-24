// Cross-federation space proxy: one router gate intercepts requests for
// spaces whose origin is a federation peer and forwards them to that origin
// over the signed channel, using a scoped session minted for the acting
// user's shadow account. Access is enforced by the origin on every request
// (its own role_on_space against the shadow's grants) — this side only
// decides WHERE to forward. Registration order matters: the gate runs after
// the must-change-password guard on the composed api router.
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

// Cached shadow sessions per origin domain. Tokens are server-held (never
// seen by the SPA) and expire at the origin after an hour; the entry is
// refreshed at half-life and re-minted on a 401 with one retry.
std::mutex session_mu;
std::map<std::string, std::pair<std::string, std::chrono::steady_clock::time_point>> session_cache;

net::awaitable<std::string> origin_session(net::any_io_executor ex, fed::instance* fed,
                                           const fed::friend_pin& peer, const auth::user& actor) {
    {
        const std::lock_guard lock{session_mu};
        if (auto it = session_cache.find(peer.domain); it != session_cache.end()) {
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
        session_cache[peer.domain] = {token,
                                      std::chrono::steady_clock::now() + std::chrono::minutes{30}};
    }
    co_return token;
}

// Extracts the space id a request is operating on: the segment after
// /api/v1/spaces/ for space-scoped paths, or the X-Ether-Space header for
// node-scoped and chunk routes (a client-supplied hint — it only picks
// WHICH origin to ask; the origin's own grants do the authorizing).
std::optional<std::string> space_of(const request& req) {
    spdlog::debug("space_of: target={}", std::string{req.target()});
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
        // /api/v1/spaces (the list) and /spaces/order never proxy (owner-
        // side); every {sid}-scoped path does — a remote space is never
        // owned locally.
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
        const std::string_view header{req["X-Ether-Space"]};
        if (!header.empty()) {
            return std::string{header};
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

// Streams a remote file to the SPA: the origin hands over the current
// version's chunk hashes and the relay pulls them one at a time (each well
// under the body limits), so a multi-gigabyte file never buffers whole.
struct remote_chunk_source : http::body_source {
    net::any_io_executor ex;
    fed::instance* fed = nullptr;
    fed::friend_pin peer;
    std::string session;
    std::vector<std::string> hashes;
    std::size_t index = 0;

    net::awaitable<std::optional<std::vector<std::byte>>> next() override {
        if (index >= hashes.size()) {
            co_return std::nullopt;
        }
        const auto chunk =
            co_await fed::raw_call(ex, *fed, peer, "GET", "/api/v1/chunks/" + hashes[index++], "",
                                   {{"Authorization", "Bearer " + session}});
        co_return std::vector<std::byte>{
            reinterpret_cast<const std::byte*>(chunk.body.data()),
            reinterpret_cast<const std::byte*>(chunk.body.data() + chunk.body.size())};
    }
};

} // namespace

http::router::guard federation_proxy_gate(db::pool* pool, fed::instance* fed) {
    return [pool, fed](const request& req) -> net::awaitable<std::optional<http::response>> {
        spdlog::debug("proxy gate: invoked target={} fed-null={} domain='{}'",
                      std::string{req.target()}, fed == nullptr,
                      fed != nullptr ? fed->domain() : std::string{"(none)"});
        if (fed == nullptr || fed->domain().empty()) {
            co_return std::nullopt;
        }
        const std::string target{req.target()};
        // Websocket upgrades and the auth surface never proxy.
        if (!target.starts_with("/api/v1/") || target.starts_with("/api/v1/events") ||
            target.starts_with("/api/v1/auth")) {
            spdlog::debug("proxy gate: skip target {}", target);
            co_return std::nullopt;
        }
        // Bearer header first (the SPA's normal auth); ?token= as the media
        // fallback.
        const auto token =
            auth::bearer_token(req).has_value() ? auth::bearer_token(req) : auth::query_token(req);
        if (!token.has_value()) {
            spdlog::debug("proxy gate: skip no token");
            co_return std::nullopt;
        }
        const auto actor = co_await auth::resolve_session(*pool, *token);
        if (!actor.has_value()) {
            spdlog::debug("proxy gate: skip no session");
            co_return std::nullopt;
        }
        const auto sid = space_of(req);
        spdlog::debug("proxy gate: target={} sid={}", target,
                      sid.has_value() ? *sid : std::string{"(none)"});
        if (!sid.has_value()) {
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

        // Download relay: chunk-list first, then per-chunk streaming.
        if (req.method() == boost::beast::http::verb::get && target.ends_with("/content")) {
            const std::string hashes_target =
                target.substr(0, target.size() - std::string{"/content"}.size()) + "/hashes";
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
            source->session = session;
            source->hashes = std::move(hashes);
            http::response_base head{http::status::ok, 11};
            head.set(boost::beast::http::field::content_type, "application/octet-stream");
            co_return http::response::streamed(std::move(head), std::move(source));
        }

        // Everything else: forward verbatim and pass the response through.
        auto upstream = co_await fed::raw_call(ex, *fed, *peer, req.method_string(), target,
                                               req.body(), auth_header, 32 * 1024 * 1024);
        if (upstream.status == 401) {
            // Session expired mid-flight: re-mint once and retry.
            {
                const std::lock_guard lock{session_mu};
                session_cache.erase(origin_domain);
            }
            const std::string fresh = co_await origin_session(ex, fed, *peer, *actor);
            upstream =
                co_await fed::raw_call(ex, *fed, *peer, req.method_string(), target, req.body(),
                                       {{"Authorization", "Bearer " + fresh}}, 32 * 1024 * 1024);
        }
        http::response res{static_cast<http::status>(upstream.status), 11};
        res.set(boost::beast::http::field::content_type, upstream.content_type);
        res.body() = std::move(upstream.body);
        res.prepare_payload();
        co_return std::optional<http::response>(std::move(res));
    };
}

} // namespace ether::sync
