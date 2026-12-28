#pragma once

// Shared internals of the route wiring TUs: aliases, query helpers and the
// JSON serializers every domain file uses. Not installed, not public.

#include <boost/json.hpp>
#include <map>
#include <optional>
#include <string>
#include <string_view>

#include <ether/db/pool.hpp>
#include <ether/http/router.hpp>
#include <ether/http/server.hpp>
#include <ether/store/store.hpp>
#include <ether/sync/federation.hpp>
#include <ether/sync/repo.hpp>
#include <ether/sync/routes.hpp>

namespace ether::sync {

namespace http = ether::http;
namespace auth = ether::auth;
namespace db = ether::db;
namespace store = ether::store;
namespace json = boost::json;
using request = http::request;
using response = http::response;
using params = std::map<std::string, std::string>;

// ---- domain wiring (routes_*.cpp) -------------------------------------------
void wire_files_routes(http::router& routes, db::pool& pool, store::store& storage);
void wire_collab_routes(http::router& routes, db::pool& pool, store::store& storage);
void wire_board_routes(http::router& routes, db::pool& pool);
void wire_notes_routes(http::router& routes, db::pool& pool);
void wire_feeds_routes(http::router& routes, db::pool& pool);
void wire_audio_routes(http::router& routes, db::pool& pool);
void wire_calendar_routes(http::router& routes, db::pool& pool);
void wire_recipes_routes(http::router& routes, db::pool& pool, store::store& storage);
void wire_contacts_routes(http::router& routes, db::pool& pool);
void wire_chat_routes(http::router& routes, db::pool& pool, fed::instance* fed = nullptr);
void wire_social_routes(http::router& routes, db::pool& pool, fed::instance* fed = nullptr);
// Cross-federation space proxy: intercepts requests for spaces whose origin
// is a federation peer and forwards them over the signed channel.
http::router::guard federation_proxy_gate(db::pool* pool, fed::instance* fed);
void wire_vault_routes(http::router& routes, db::pool& pool, store::store& storage);
void wire_backup_routes(http::router& routes, db::pool& pool, store::store& storage);
void wire_admin_routes(http::router& routes, db::pool& pool, store::store& storage);

// ---- shared helpers (routes_detail.cpp) --------------------------------------
// Resolves "username" (a local account) or "user@domain" (a federation
// shadow, upserted through the peer's directory — requires a pinned peer)
// to {id, username, domain}. Throws http_error on bad input.
http::net::awaitable<json::object> resolve_handle_principal(db::pool& pool, fed::instance* fed,
                                                            const std::string& handle);
std::optional<std::string> query_param(const request& req, std::string_view key);
std::int64_t query_int(const request& req, std::string_view key, std::int64_t fallback);
json::value space_json(const space_info& space);
json::value node_json(const node_info& node);
json::value grant_json(const grant_info& grant);
json::value shared_json(const shared_entry& entry);
json::value entry_json(const journal_entry& entry);
json::value post_json(const board_post& post);
// One serializer for the shared transport state: routes (with can_edit) and
// the journal NOTIFY (without) must stay byte-compatible for listeners.
json::object audio_player_state_json(const audio_player_state& state);
std::vector<manifest_chunk> parse_manifest(const json::object& body, std::uint64_t& size);
std::string_view content_mime(std::string_view name);
http::net::awaitable<void> index_photo_meta(db::pool& pool, store::store& storage,
                                            const auth::user& actor, const std::string& space_id,
                                            const node_info& node);
http::net::awaitable<void> index_audio_meta(db::pool& pool, store::store& storage,
                                            const auth::user& actor, const std::string& space_id,
                                            const node_info& node);
// A bare ECDH P-256 SPKI check: chat keys ride federation events (introduce,
// friend payloads), and junk must not land in chat_identities.
bool is_p256_spki(const std::string& text);

} // namespace ether::sync
