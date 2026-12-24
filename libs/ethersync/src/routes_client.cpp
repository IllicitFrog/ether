// Client version banner: native clients compare their build against the
// server's and warn the user when they drift apart.
#include "routes_detail.hpp"

#include <ether/http/json.hpp>

namespace ether::sync {

namespace json = boost::json;

void wire_client_routes(http::router& routes, std::string version) {
    // Unauthenticated: a version string leaks nothing and lets a not-yet-
    // signed-in client flag the mismatch before it logs in.
    routes.add(http::verb::get, "/api/v1/version",
               [version = std::move(version)](const request&,
                                              const params&) -> http::net::awaitable<response> {
                   co_return http::make_json(http::status::ok, json::object{{"version", version}});
               });
}

} // namespace ether::sync
