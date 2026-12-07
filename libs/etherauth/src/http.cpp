#include "ether/auth/http.hpp"

#include <strings.h>

#include <ether/http/problem.hpp>

namespace ether::auth {

std::optional<std::string> bearer_token(const http::request& req) {
    const auto it = req.find(http::field::authorization);
    if (it == req.end()) {
        return std::nullopt;
    }
    const std::string_view value{it->value().data(), it->value().size()};
    if (value.size() <= 7 || value[6] != ' ' || strncasecmp(value.data(), "bearer", 6) != 0) {
        return std::nullopt;
    }
    return std::string{value.substr(7)};
}

std::optional<std::string> query_token(const http::request& req) {
    const std::string_view target{req.target().data(), req.target().size()};
    const auto pos = target.find("token=");
    if (pos == std::string_view::npos) {
        return std::nullopt;
    }
    std::string_view value = target.substr(pos + 6);
    const auto end = value.find('&');
    if (end != std::string_view::npos) {
        value = value.substr(0, end);
    }
    if (value.empty()) {
        return std::nullopt;
    }
    return std::string{value};
}

net::awaitable<user> require_user(db::pool& pool, const http::request& req) {
    const auto token = bearer_token(req);
    if (!token.has_value()) {
        throw http::http_error{http::status::unauthorized, "Missing bearer token"};
    }
    const auto found = co_await resolve_session(pool, *token);
    if (!found.has_value()) {
        throw http::http_error{http::status::unauthorized, "Invalid or expired session"};
    }
    co_return *found;
}

} // namespace ether::auth
