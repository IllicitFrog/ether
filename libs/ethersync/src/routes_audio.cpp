// Audio space routes: the track list, the shared transport, duration fills.
#include "routes_detail.hpp"

#include <ether/auth/http.hpp>
#include <ether/content/hash.hpp>
#include <ether/http/json.hpp>
#include <ether/http/problem.hpp>

#include <array>
#include <cstddef>
#include <optional>
#include <string_view>
#include <vector>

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

// from_hex is hash-shaped (64 chars); covers are arbitrary blobs, so decode
// the encode(..., 'hex') cell here.
std::vector<std::byte> decode_hex(std::string_view hex) {
    const auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') {
            return c - '0';
        }
        if (c >= 'a' && c <= 'f') {
            return c - 'a' + 10;
        }
        if (c >= 'A' && c <= 'F') {
            return c - 'A' + 10;
        }
        throw http::http_error{http::status::internal_server_error, "Bad cover encoding"};
    };
    if (hex.size() % 2 != 0) {
        throw http::http_error{http::status::internal_server_error, "Bad cover encoding"};
    }
    std::vector<std::byte> out;
    out.reserve(hex.size() / 2);
    for (std::size_t i = 0; i < hex.size(); i += 2) {
        out.push_back(static_cast<std::byte>(nibble(hex[i]) * 16 + nibble(hex[i + 1])));
    }
    return out;
}

json::object track_json(const audio_track& track) {
    return json::object{{"id", track.id},
                        {"name", track.name},
                        {"size", track.size},
                        {"duration_ms", track.duration_ms},
                        {"title", track.title},
                        {"artist", track.artist},
                        {"album", track.album},
                        {"album_artist", track.album_artist},
                        {"genre", track.genre},
                        {"codec", track.codec},
                        {"track_no", track.track_no},
                        {"disc_no", track.disc_no},
                        {"year", track.year},
                        {"bitrate_kbps", track.bitrate_kbps},
                        {"sample_rate_hz", track.sample_rate_hz},
                        {"channels", track.channels},
                        {"has_cover", track.has_cover}};
}

json::object playlist_json(const audio_playlist& playlist) {
    return json::object{{"id", playlist.id},
                        {"name", playlist.name},
                        {"track_count", playlist.track_count},
                        {"updated_at", playlist.updated_at}};
}

// The stored mime column is whatever the tag library read at commit; cover bytes
// feed <img> tags — trust only the magic, unknown leaves as an inert octet stream.
std::string_view sniff_cover_mime(const std::vector<std::byte>& bytes) {
    const auto leads = [&bytes](const auto& magic) {
        if (bytes.size() < magic.size()) {
            return false;
        }
        for (std::size_t i = 0; i < magic.size(); i += 1) {
            if (static_cast<unsigned char>(magic[i]) != std::to_integer<unsigned char>(bytes[i])) {
                return false;
            }
        }
        return true;
    };
    if (leads(std::array<unsigned char, 3>{0xFF, 0xD8, 0xFF})) {
        return "image/jpeg";
    }
    if (leads(std::array<unsigned char, 8>{0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A})) {
        return "image/png";
    }
    if (leads(std::array<unsigned char, 6>{'G', 'I', 'F', '8', '7', 'a'}) ||
        leads(std::array<unsigned char, 6>{'G', 'I', 'F', '8', '9', 'a'})) {
        return "image/gif";
    }
    static constexpr std::array<unsigned char, 4> kWebp{'W', 'E', 'B', 'P'};
    if (leads(std::array<unsigned char, 4>{'R', 'I', 'F', 'F'}) && bytes.size() >= 12 &&
        std::equal(
            bytes.begin() + 8, bytes.begin() + 12, kWebp.begin(),
            [](std::byte b, unsigned char m) { return std::to_integer<unsigned char>(b) == m; })) {
        return "image/webp";
    }
    if (leads(std::array<unsigned char, 2>{'B', 'M'})) {
        return "image/bmp";
    }
    return "application/octet-stream";
}

} // namespace

void wire_audio_routes(http::router& routes, db::pool& pool) {
    routes.add(http::verb::get, "/api/v1/spaces/{sid}/audio/tracks",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto tracks = co_await audio_tracks(pool, actor, p.at("sid"));
                   json::array rows;
                   for (const auto& track : tracks) {
                       rows.push_back(track_json(track));
                   }
                   co_return http::make_json(http::status::ok,
                                             json::object{{"tracks", std::move(rows)}});
               });

    routes.add(
        http::verb::get, "/api/v1/nodes/{nid}/audio-cover",
        [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
            // Media elements cannot send headers; the token rides in the query.
            std::optional<std::string> bearer = auth::bearer_token(req);
            if (!bearer.has_value()) {
                bearer = query_param(req, "token");
            }
            const auto actor = co_await auth::resolve_session(pool, bearer.value_or(""));
            if (!actor.has_value()) {
                co_return http::make_problem(http::status::unauthorized, "Missing bearer token");
            }
            const node_info node = co_await get_node(pool, *actor, p.at("nid"));
            (void)node;
            const auto rows = co_await pool.query(
                "SELECT encode(c.hash, 'hex'), encode(c.data, 'hex'), c.mime FROM audio_meta am "
                "JOIN audio_covers c ON c.space_id = am.space_id AND c.hash = am.cover_hash "
                "WHERE am.node_id = $1::uuid",
                {std::string{p.at("nid")}});
            if (rows.rows.empty()) {
                throw http::http_error{http::status::not_found, "No cover art",
                                       "the track carries no embedded cover"};
            }
            const auto bytes = decode_hex(*rows.rows[0].cells[1]);
            response res{http::status::ok, 11};
            // The mime column is advisory only: sniffed bytes decide the
            // content type a browser will act on.
            res.set(http::field::content_type, sniff_cover_mime(bytes));
            // The hash is the cover's content address: an updated cover gets a
            // fresh ETag, so browser caches revalidate without a repull.
            res.set(http::field::etag, "\"" + *rows.rows[0].cells[0] + "\"");
            res.body() = std::string{reinterpret_cast<const char*>(bytes.data()), bytes.size()};
            res.prepare_payload();
            co_return res;
        });

    routes.add(http::verb::get, "/api/v1/spaces/{sid}/player",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto state = co_await get_audio_player(pool, actor, p.at("sid"));
                   co_return http::make_json(http::status::ok, audio_player_state_json(state));
               });

    routes.add(
        http::verb::put, "/api/v1/spaces/{sid}/player",
        [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            const auto body = http::require_object(req);
            // node_id rides absent/null for stop and clear; expected_version
            // is the optimistic-concurrency token the editor last saw.
            std::optional<std::string> node_id;
            if (const auto* value = body.if_contains("node_id");
                value != nullptr && !value->is_null()) {
                if (!value->is_string()) {
                    throw http::http_error{http::status::bad_request, "Invalid request field",
                                           "expected a string or null field: node_id"};
                }
                node_id = std::string{value->get_string()};
            }
            // Queue fields are optional: present string = set the queue
            // context, present null = clear it, absent = keep it.
            std::optional<std::optional<std::string>> playlist_id;
            if (const auto* value = body.if_contains("playlist_id"); value != nullptr) {
                if (value->is_null()) {
                    playlist_id = std::optional<std::string>{};
                } else if (value->is_string()) {
                    playlist_id = std::optional<std::string>{value->get_string()};
                } else {
                    throw http::http_error{http::status::bad_request, "Invalid request field",
                                           "expected a string or null field: playlist_id"};
                }
            }
            std::optional<std::int64_t> playlist_pos;
            if (const auto* value = body.if_contains("playlist_pos"); value != nullptr) {
                if (!value->is_int64()) {
                    throw http::http_error{http::status::bad_request, "Invalid request field",
                                           "expected an integer field: playlist_pos"};
                }
                playlist_pos = value->get_int64();
            }
            std::optional<std::string> repeat_mode;
            if (const auto* value = body.if_contains("repeat_mode"); value != nullptr) {
                if (!value->is_string()) {
                    throw http::http_error{http::status::bad_request, "Invalid request field",
                                           "expected a string field: repeat_mode"};
                }
                repeat_mode = std::string{value->get_string()};
            }
            const auto state = co_await set_audio_player(
                pool, actor, p.at("sid"), node_id, require_int(body, "position_ms"),
                require_bool(body, "playing"), require_int(body, "expected_version"), playlist_id,
                playlist_pos, repeat_mode);
            co_return http::make_json(http::status::ok, audio_player_state_json(state));
        });

    routes.add(http::verb::get, "/api/v1/spaces/{sid}/audio/playlists",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto lists = co_await audio_playlists_list(pool, actor, p.at("sid"));
                   json::array rows;
                   for (const auto& list : lists) {
                       rows.push_back(json::object{{"id", list.id},
                                                   {"name", list.name},
                                                   {"track_count", list.track_count},
                                                   {"updated_at", list.updated_at}});
                   }
                   co_return http::make_json(http::status::ok,
                                             json::object{{"playlists", std::move(rows)}});
               });

    routes.add(http::verb::post, "/api/v1/spaces/{sid}/audio/playlists",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   if (const auto* name = body.if_contains("name");
                       name == nullptr || !name->is_string()) {
                       throw http::http_error{http::status::bad_request, "Invalid request field",
                                              "expected a string field: name"};
                   }
                   const auto created = co_await audio_playlist_create(
                       pool, actor, p.at("sid"), body.at("name").get_string());
                   co_return http::make_json(http::status::created, playlist_json(created));
               });

    routes.add(
        http::verb::get, "/api/v1/spaces/{sid}/audio/playlists/{plid}",
        [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            const auto list = co_await audio_playlist_get(pool, actor, p.at("sid"), p.at("plid"));
            json::array items;
            for (const auto& entry : list.tracks) {
                json::object row = track_json(entry.track);
                row["position"] = entry.position;
                items.push_back(std::move(row));
            }
            co_return http::make_json(
                http::status::ok,
                json::object{{"id", list.id}, {"name", list.name}, {"tracks", std::move(items)}});
        });

    routes.add(
        http::verb::put, "/api/v1/spaces/{sid}/audio/playlists/{plid}",
        [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            const auto body = http::require_object(req);
            std::optional<std::string> name;
            if (const auto* value = body.if_contains("name"); value != nullptr) {
                if (!value->is_string()) {
                    throw http::http_error{http::status::bad_request, "Invalid request field",
                                           "expected a string field: name"};
                }
                name = std::string{value->get_string()};
            }
            std::optional<std::vector<std::string>> node_ids;
            if (const auto* value = body.if_contains("node_ids"); value != nullptr) {
                if (!value->is_array()) {
                    throw http::http_error{http::status::bad_request, "Invalid request field",
                                           "expected an array field: node_ids"};
                }
                node_ids = std::vector<std::string>{};
                for (const auto& entry : value->get_array()) {
                    if (!entry.is_string()) {
                        throw http::http_error{http::status::bad_request, "Invalid request field",
                                               "node_ids must carry track ids"};
                    }
                    node_ids->push_back(std::string{entry.get_string()});
                }
            }
            if (!name.has_value() && !node_ids.has_value()) {
                throw http::http_error{http::status::bad_request, "Nothing to update",
                                       "send name and/or node_ids"};
            }
            const auto saved =
                co_await audio_playlist_put(pool, actor, p.at("sid"), p.at("plid"), name, node_ids);
            co_return http::make_json(http::status::ok, playlist_json(saved));
        });

    routes.add(http::verb::delete_, "/api/v1/spaces/{sid}/audio/playlists/{plid}",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   co_await audio_playlist_delete(pool, actor, p.at("sid"), p.at("plid"));
                   response res{http::status::no_content, 11};
                   res.prepare_payload();
                   co_return res;
               });

    routes.add(http::verb::get, "/api/v1/spaces/{sid}/musicbrainz/search",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   // The web seeds the query from the track's tags and shows
                   // the results for review; nothing is applied here.
                   const auto body = co_await musicbrainz_search(
                       pool, actor, p.at("sid"), query_param(req, "q").value_or(""),
                       query_param(req, "entity").value_or("recording"));
                   co_return http::make_json(http::status::ok, json::parse(body));
               });

    routes.add(http::verb::get, "/api/v1/spaces/{sid}/musicbrainz/release/{rid}",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   // One release detail feeds the whole album-match flow.
                   const auto body =
                       co_await musicbrainz_release(pool, actor, p.at("sid"), p.at("rid"));
                   co_return http::make_json(http::status::ok, json::parse(body));
               });

    routes.add(http::verb::post, "/api/v1/spaces/{sid}/audio/{nid}/musicbrainz-apply",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   musicbrainz_fields fields;
                   const auto opt_str = [&body](const char* key) -> std::string {
                       const auto* value = body.if_contains("fields");
                       if (value == nullptr || !value->is_object()) {
                           return "";
                       }
                       const auto* field = value->as_object().if_contains(key);
                       return field != nullptr && field->is_string()
                                  ? std::string{field->as_string()}
                                  : std::string{};
                   };
                   const auto opt_int = [&body](const char* key) -> int {
                       const auto* value = body.if_contains("fields");
                       if (value == nullptr || !value->is_object()) {
                           return 0;
                       }
                       const auto* field = value->as_object().if_contains(key);
                       return field != nullptr && field->is_int64()
                                  ? static_cast<int>(field->as_int64())
                                  : 0;
                   };
                   fields.title = opt_str("title");
                   fields.artist = opt_str("artist");
                   fields.album = opt_str("album");
                   fields.album_artist = opt_str("album_artist");
                   fields.track_no = opt_int("track_no");
                   fields.year = opt_int("year");
                   fields.genre = opt_str("genre");
                   std::string release_id;
                   if (const auto* value = body.if_contains("release_id");
                       value != nullptr && value->is_string()) {
                       release_id = std::string{value->as_string()};
                   }
                   std::int64_t duration_ms = 0;
                   if (const auto* value = body.if_contains("duration_ms");
                       value != nullptr && value->is_int64()) {
                       duration_ms = value->as_int64();
                   }
                   const bool cover = body.if_contains("cover") != nullptr &&
                                      body.at("cover").is_bool() && body.at("cover").as_bool();
                   co_await musicbrainz_apply(pool, actor, p.at("nid"), fields, release_id,
                                              duration_ms, cover);
                   response res{http::status::no_content, 11};
                   res.prepare_payload();
                   co_return res;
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
