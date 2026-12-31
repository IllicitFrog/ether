#pragma once

#include <string>

#include <ether/db/pool.hpp>
#include <ether/http/router.hpp>
#include <ether/http/server.hpp>
#include <ether/store/store.hpp>
#include <ether/sync/federation.hpp>
#include <ether/sync/repo.hpp>

#include <functional>

namespace ether::sync {

// Registers the sync API routes (spaces, nodes, versions, chunks, changes).
// `fed` is null when federation is off (no server.domain configured). `hub`
// backs call availability (call-ready bookkeeping off events sockets).
void wire_sync_routes(http::router& routes, db::pool& pool, store::store& storage,
                      fed::instance* fed = nullptr, http::ws_hub* hub = nullptr);

// Streams a node's bytes chunk-by-chunk: one chunk of memory per response
// instead of the file's whole size (shared by node, share and WOPI routes).
http::net::awaitable<http::response> streamed_content(db::pool& pool, store::store& storage,
                                                      const node_info& node, std::string_view mime);

// The same streamer honoring a single-byte Range header (206 slices, 416 on
// unsatisfiable): audio/video elements seek by re-requesting ranges. The
// plain form above stays for protocols that never ask for ranges (WOPI).
// A non-empty `download_name` adds Content-Disposition: attachment — the
// download button's way to force a save in every engine.
http::net::awaitable<http::response> streamed_content_ranged(db::pool& pool, store::store& storage,
                                                             const node_info& node,
                                                             std::string_view mime,
                                                             const http::request& req,
                                                             std::string_view download_name = {});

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

// Disaster-recovery routes (admin role): the store manifest / raw objects /
// master key + pg_dump stream for backup sync, and the restore-mode write
// side (objects straight into the empty store, staged dump pieces, finalize
// and the page-armed apply that exits the process for a systemd restart).
// `on_restart` runs ~500 ms after a successful apply (response flushed):
// etherd's default exits the process with code 42 so systemd restarts onto
// the restored data; tests pass a no-op to keep the process alive.
void wire_dr_routes(http::router& routes, db::pool& pool, store::store& storage,
                    std::function<void()> on_restart = {});

// The server's version banner for native clients (GET /api/v1/version).
void wire_client_routes(http::router& routes, std::string version);

// Authorizer for the /api/v1/events WebSocket endpoint: ?token=&space= must
// resolve to a session owning that space.
// `consume_ticket` (optional) resolves a one-time ws-ticket issued by
// POST /api/v1/ws-ticket into a user id plus its call capability — lets the
// SPA connect its events websocket without the session token riding in the
// URL. The bearer token query param keeps working for native clients.
// Call-capable sockets (tray, phone) stamp and clear the user's
// call_ready_at, which drives call availability for contacts.
http::ws_config
make_ws_config(db::pool& pool, http::ws_hub* hub = nullptr,
               std::function<std::optional<std::pair<std::string, bool>>(const std::string& ticket)>
                   consume_ticket = {});

} // namespace ether::sync
