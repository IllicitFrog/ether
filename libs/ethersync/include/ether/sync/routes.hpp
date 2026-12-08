#pragma once

#include <ether/db/pool.hpp>
#include <ether/http/router.hpp>
#include <ether/http/server.hpp>
#include <ether/store/store.hpp>

namespace ether::sync {

// Registers the sync API routes (spaces, nodes, versions, chunks, changes).
void wire_sync_routes(http::router& routes, db::pool& pool, store::store& storage);

// Authorizer for the /api/v1/events WebSocket endpoint: ?token=&space= must
// resolve to a session owning that space.
http::ws_config make_ws_config(db::pool& pool);

} // namespace ether::sync
