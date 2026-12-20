// Audio space routes: the track list, the shared transport, duration fills.
#include "routes_detail.hpp"

#include <ether/auth/http.hpp>
#include <ether/http/json.hpp>
#include <ether/http/problem.hpp>

#include <optional>

namespace ether::sync {

namespace {

// The player's body fields are strict: wrong shapes are 400s, not surprises.
std::int64_t require_int(const json::object& body, const char* key) {
    const auto* value = body.if_contains(key);
    if (value == nullptr || !value->is_int64()) {
        throw http::http_error{http::status::bad_request, "Invalid request field",
                               std::string{"expected an integer field: "} + key};
    }
    return value->get_int64();
}

bool require_bool(const json::object& body, const char* key) {
    const auto* value = body.if_contains(key);
    if (value == nullptr || !value->is_bool()) {
        throw http::http_error{http::status::bad_request, "Invalid request field",
                               std::string{"expected a boolean field: "} + key};
    }
    return value->get_bool();
}

} // namespace

void wire_audio_routes(http::router& routes, db::pool& pool) {
    routes.add(http::verb::get, "/api/v1/spaces/{sid}/audio/tracks",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto tracks = co_await audio_tracks(pool, actor, p.at("sid"));
                   json::array rows;
                   for (const auto& track : tracks) {
                       rows.push_back(json::object{{"id", track.id},
                                                   {"name", track.name},
                                                   {"size", track.size},
                                                   {"duration_ms", track.duration_ms}});
                   }
                   co_return http::make_json(http::status::ok,
                                             json::object{{"tracks", std::move(rows)}});
               });

    routes.add(http::verb::get, "/api/v1/spaces/{sid}/player",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto state = co_await get_audio_player(pool, actor, p.at("sid"));
                   co_return http::make_json(http::status::ok, audio_player_state_json(state));
               });

    routes.add(http::verb::put, "/api/v1/spaces/{sid}/player",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   // node_id rides absent/null for stop and clear; expected_version
                   // is the optimistic-concurrency token the editor last saw.
                   std::optional<std::string> node_id;
                   if (const auto* value = body.if_contains("node_id");
                       value != nullptr && !value->is_null()) {
                       if (!value->is_string()) {
                           throw http::http_error{http::status::bad_request,
                                                  "Invalid request field",
                                                  "expected a string or null field: node_id"};
                       }
                       node_id = std::string{value->get_string()};
                   }
                   const auto state = co_await set_audio_player(
                       pool, actor, p.at("sid"), node_id, require_int(body, "position_ms"),
                       require_bool(body, "playing"), require_int(body, "expected_version"));
                   co_return http::make_json(http::status::ok, audio_player_state_json(state));
               });

    routes.add(http::verb::put, "/api/v1/nodes/{nid}/audio-duration",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   co_await set_audio_duration(pool, actor, p.at("nid"),
                                               require_int(body, "duration_ms"));
                   response res{http::status::no_content, 11};
                   res.prepare_payload();
                   co_return res;
               });
}

} // namespace ether::sync
