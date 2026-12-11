#pragma once

#include <cstddef>

#include <ether/auth/password.hpp>
#include <ether/db/pool.hpp>
#include <ether/http/metrics.hpp>
#include <ether/http/router.hpp>

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>

namespace etherd {

namespace http = ether::http;
namespace db = ether::db;
namespace auth = ether::auth;

// Brute-force budgets for the auth endpoints (fixed window per username).
struct auth_limits {
    std::size_t login_per_min{10};
    std::size_t register_per_min{5};
    // Minimum accepted password length for new passwords (register/change).
    unsigned min_password_len{10};
    // Closed signups: POST /api/v1/auth/register returns 403 when false.
    bool open_registration{true};
};

// One-time short-lived tickets for the events websocket, so session tokens
// stop riding in connection URLs (access logs, browser history). Issued by
// POST /api/v1/ws-ticket, consumed once by the ws authorize path.
class ws_tickets {
  public:
    // Returns the opaque ticket for the user.
    std::string issue(const std::string& user_id);
    // Consumes a ticket: returns its user id once, then never again.
    std::optional<std::string> consume(const std::string& ticket);

  private:
    std::mutex mu_;
    std::unordered_map<std::string, std::pair<std::string, std::chrono::steady_clock::time_point>>
        open_;
};

// API surface (TLS listener): register / login / me / logout / admin ping.
void wire_api_routes(http::router& routes, db::pool& pool, const auth::password_params& pw_params,
                     const auth_limits& limits = {}, std::shared_ptr<ws_tickets> tickets = {});

// Ops surface (plain localhost listener): /healthz and /metrics.
void wire_ops_routes(http::router& routes, db::pool& pool, http::registry& metrics);

} // namespace etherd
