#pragma once

#include <boost/asio/awaitable.hpp>
#include <optional>
#include <string>
#include <vector>

#include <ether/auth/sessions.hpp>
#include <ether/http/types.hpp>

namespace ether::auth {

// Bearer token from the Authorization header, or nullopt.
std::optional<std::string> bearer_token(const http::request& req);

// Token from a ?token= query parameter (WebSocket clients cannot set headers).
std::optional<std::string> query_token(const http::request& req);

// Resolves the session user or throws http_error(401).
net::awaitable<user> require_user(db::pool& pool, const http::request& req);

} // namespace ether::auth
