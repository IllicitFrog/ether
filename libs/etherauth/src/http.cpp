#include "ether/auth/http.hpp"

#include <strings.h>

#include <ether/http/problem.hpp>

#include <boost/url.hpp>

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
    // Media elements (<img src>, <video>) cannot send headers: the token rides
    // in the query string. Parse the query properly so "access_token=" (the
    // WOPI flow) is not mistaken for it.
    const auto parsed = boost::urls::parse_origin_form(req.target());
    if (!parsed.has_value()) {
        return std::nullopt;
    }
    for (const auto& param : parsed->params()) {
        if (param.key == "token" && !param.value.empty()) {
            return std::string{param.value.begin(), param.value.end()};
        }
    }
    return std::nullopt;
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
