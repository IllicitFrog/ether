#pragma once

#include <string>

#include <ether/db/pool.hpp>
#include <ether/http/router.hpp>
#include <ether/http/server.hpp>
#include <ether/store/store.hpp>

namespace ether::sync {

// Registers the sync API routes (spaces, nodes, versions, chunks, changes).
void wire_sync_routes(http::router& routes, db::pool& pool, store::store& storage);

// Registers the WOPI host endpoints (/wopi/files/...) plus the SPA's office
// helper routes. Empty `office_url` keeps editing disabled (editor-info
// answers 503) while the protocol endpoints stay mounted.
void wire_wopi_routes(http::router& routes, db::pool& pool, store::store& storage,
                      std::string office_url, std::string office_wopi_url);

// Authorizer for the /api/v1/events WebSocket endpoint: ?token=&space= must
// resolve to a session owning that space.
http::ws_config make_ws_config(db::pool& pool);

} // namespace ether::sync
