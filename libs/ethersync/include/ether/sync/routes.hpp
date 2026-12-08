#pragma once

#include <ether/db/pool.hpp>
#include <ether/http/router.hpp>
#include <ether/http/server.hpp>
#include <ether/plugin/manager.hpp>
#include <ether/store/store.hpp>

namespace ether::sync {

// Registers the sync API routes (spaces, nodes, versions, chunks, changes).
// plugins may be null (plugin hooks disabled); when set, space kinds come
// from it and commits fire on_commit extraction.
void wire_sync_routes(http::router& routes, db::pool& pool, store::store& storage,
                      plugin::manager* plugins = nullptr);

// Authorizer for the /api/v1/events WebSocket endpoint: ?token=&space= must
// resolve to a session owning that space.
http::ws_config make_ws_config(db::pool& pool);

} // namespace ether::sync
