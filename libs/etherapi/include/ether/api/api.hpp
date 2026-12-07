#pragma once

#include <ether/auth/password.hpp>
#include <ether/db/pool.hpp>
#include <ether/http/metrics.hpp>
#include <ether/http/router.hpp>

namespace etherd {

namespace http = ether::http;
namespace db = ether::db;
namespace auth = ether::auth;

// API surface (TLS listener): register / login / me / logout / admin ping.
void wire_api_routes(http::router& routes, db::pool& pool, const auth::password_params& pw_params);

// Ops surface (plain localhost listener): /healthz and /metrics.
void wire_ops_routes(http::router& routes, db::pool& pool, http::registry& metrics);

} // namespace etherd
