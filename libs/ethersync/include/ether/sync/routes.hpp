#pragma once

#include <string>

#include <ether/db/pool.hpp>
#include <ether/http/router.hpp>
#include <ether/http/server.hpp>
#include <ether/store/store.hpp>
#include <ether/sync/repo.hpp>

#include <ether/sync/federation.hpp>

namespace ether::sync {

// Registers the sync API routes (spaces, nodes, versions, chunks, changes).
void wire_sync_routes(http::router& routes, db::pool& pool, store::store& storage,
                      fed::instance* fed = nullptr);

// Streams a node's bytes chunk-by-chunk: one chunk of memory per response
// instead of the file's whole size (shared by node, share and WOPI routes).
http::net::awaitable<http::response> streamed_content(db::pool& pool, store::store& storage,
                                                      const node_info& node, std::string_view mime);

// Registers the WOPI host endpoints (/wopi/files/...) plus the SPA's office
// helper routes. Empty `office_url` keeps editing disabled (editor-info and
// editor-config answer 503) while the protocol endpoints stay mounted.
// Empty `office_jwt_secret` leaves the editor-config's DocsAPI config
// unsigned; otherwise it carries an HS256 browser JWT. `same_origin_proxy`
// rewrites the editor urlsrc to a relative /office/... path for the http
// server's reverse proxy (editor served from this origin).
void wire_wopi_routes(http::router& routes, db::pool& pool, store::store& storage,
                      std::string office_url, std::string office_wopi_url,
                      std::string office_jwt_secret, bool same_origin_proxy = false);

// Authorizer for the /api/v1/events WebSocket endpoint: ?token=&space= must
// resolve to a session owning that space.
http::ws_config make_ws_config(db::pool& pool);

} // namespace ether::sync
