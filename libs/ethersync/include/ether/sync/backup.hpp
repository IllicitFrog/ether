#pragma once

#include <boost/json.hpp>

#include <ether/auth/sessions.hpp>
#include <ether/db/pool.hpp>
#include <ether/http/types.hpp>
#include <ether/store/store.hpp>

namespace ether::sync {

namespace net = boost::asio;

// Per-user backup: a store-only zip of the account's own content — original
// files in folder trees, database-backed kinds as portable documents, vault
// and chat only ever as sealed (E2EE) blobs. Download streams the archive;
// restore re-uploads it through the normal chunk pipeline (client-side
// chunked), then rebuilds spaces from the manifest.
namespace backup {

namespace json = boost::json;

// Streams the archive for the calling user as a chunked response.
net::awaitable<http::response> make_archive(db::pool& pool, store::store& storage,
                                            const auth::user& actor);

// `body` is the chunk manifest of an uploaded backup zip:
//   {"size": N, "chunks": [{"hash": hex, "size": n, "offset": n}, ...]}
// Rebuilds the spaces the manifest describes (as fresh "Restored ..." spaces,
// never merged into live data) and returns a JSON summary.
net::awaitable<boost::json::object> restore(db::pool& pool, store::store& storage,
                                            const auth::user& actor, const json::object& body);

} // namespace backup
} // namespace ether::sync
