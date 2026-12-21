#pragma once

#include <boost/asio/awaitable.hpp>

#include <ether/auth/sessions.hpp>
#include <ether/db/pool.hpp>
#include <ether/http/types.hpp>
#include <ether/store/store.hpp>

#include <cstddef>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace ether::sync::recipes_bundle {

// Recipes interchange: streaming zip export and best-effort zip import for a
// whole recipes space. The bundle format ("ether-recipes") is schema.org
// Recipe JSON-LD, one file per recipe plus images, with a manifest.json
// carrying format version and books; see docs/recipes-import-export.md.
// Import also accepts the native exports of Recipya, Mealie and Tandoor.

struct import_report {
    std::string format; // ether|recipya|mealie|tandoor
    int imported{0};
    int images{0};
    std::vector<std::string> skipped;                        // titles already in the space
    std::vector<std::pair<std::string, std::string>> failed; // title, error
};

// Body must be a zip archive. Existing recipes with the same title are
// skipped, so re-running an import never duplicates.
boost::asio::awaitable<import_report> import_zip(db::pool& pool, store::store& storage,
                                                 const auth::user& actor, std::string_view sid,
                                                 std::span<const std::byte> zip_bytes);

// Streams an ether-recipes bundle; every recipe's uploaded images ride along.
boost::asio::awaitable<http::response> export_zip(db::pool& pool, store::store& storage,
                                                  const auth::user& actor, std::string_view sid,
                                                  std::string_view generator_version);

} // namespace ether::sync::recipes_bundle
