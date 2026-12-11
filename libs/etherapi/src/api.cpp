#include "ether/api/api.hpp"

#include <boost/json.hpp>
#include <boost/url.hpp>
#include <chrono>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <strings.h>

#include <ether/auth/sessions.hpp>
#include <ether/http/json.hpp>
#include <ether/http/problem.hpp>
#include <ether/http/rate_limit.hpp>

namespace etherd {

namespace http = ether::http;
namespace db = ether::db;
namespace auth = ether::auth;
namespace {

namespace json = boost::json;
using request = http::request;
using response = http::response;

constexpr auto kSessionTtl = std::chrono::hours{7 * 24};

json::value user_json(const auth::user& user) {
    return json::object{{"id", user.id},
                        {"username", user.username},
                        {"email", user.email},
                        {"role", user.role},
                        {"must_change_password", user.must_change_password}};
}

std::optional<std::string> bearer_token(const request& req) {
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

void validate_signup(const std::string& username, const std::optional<std::string>& email,
                     const std::string& password) {
    const bool name_ok = username.size() >= 3 && username.size() <= 32 &&
                         username.find_first_not_of(
                             "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-") ==
                             std::string::npos;
    if (!name_ok) {
        throw http::http_error(http::status::bad_request, "Invalid username",
                               "3..32 characters; letters, digits, dots, underscores, dashes");
    }
    if (email.has_value()) {
        const auto at = email->find('@');
        const bool email_ok = at != std::string::npos &&
                              email->find('.', at) != std::string::npos && email->size() >= 3 &&
                              email->size() <= 254 && email->find(' ') == std::string::npos;
        if (!email_ok) {
            throw http::http_error(http::status::bad_request, "Invalid email",
                                   "must be a plausible address (local@domain.tld)");
        }
    }
    if (password.size() < 8 || password.size() > 1024) {
        throw http::http_error(http::status::bad_request, "Invalid password",
                               "password must be 8..1024 characters");
    }
}

// Verified when the email is unknown so login timing does not reveal it.
const std::string& dummy_hash() {
    static const std::string hash = auth::hash_password("ether-timing-equalizer");
    return hash;
}

} // namespace

void wire_api_routes(http::router& routes, db::pool& pool, const auth::password_params& pw_params,
                     const auth_limits& limits) {
    // Per-email brute-force throttle shared by both auth endpoints.
    const auto limiter = std::make_shared<http::rate_limiter>();
    constexpr auto kWindow = std::chrono::seconds{60};
    auto throttled = [limiter, limits, kWindow](std::string_view what, const std::string& email) {
        const std::size_t budget = what == "login" ? limits.login_per_min : limits.register_per_min;
        return !limiter->allow(std::string{what} + ":" + email, budget, kWindow);
    };

    // Accounts flagged must_change_password (boot-seeded admin, admin resets)
    // may do nothing but rotate their password. Enforced centrally so no
    // route can forget the check.
    routes.use([&pool](const request& req) -> http::net::awaitable<std::optional<response>> {
        const auto parsed = boost::urls::parse_origin_form(req.target());
        if (!parsed.has_value() || !parsed->path().starts_with("/api/v1/")) {
            co_return std::nullopt;
        }
        const std::string path{parsed->path()};
        if (path == "/api/v1/auth/password" || path == "/api/v1/auth/logout" ||
            path == "/api/v1/me") {
            co_return std::nullopt;
        }
        const auto token = bearer_token(req);
        if (!token.has_value()) {
            co_return std::nullopt;
        }
        const auto user = co_await auth::resolve_session(pool, *token);
        if (!user.has_value() || !user->must_change_password) {
            co_return std::nullopt;
        }
        co_return http::make_problem(http::status::forbidden, "Password change required",
                                     "set a new password before continuing");
    });

    routes.add(
        http::verb::post, "/api/v1/auth/register",
        [&pool, pw_params, throttled](const request& req, const std::map<std::string, std::string>&)
            -> http::net::awaitable<response> {
            const auto body = http::require_object(req);
            std::string username = http::require_string(body, "username");
            std::optional<std::string> email;
            if (const auto* value = body.if_contains("email");
                value != nullptr && value->is_string() && !value->get_string().empty()) {
                email = std::string{value->get_string()};
            }
            std::string password = http::require_string(body, "password");
            validate_signup(username, email, password);
            if (throttled("register", username)) {
                co_return http::make_problem(http::status::too_many_requests, "Too many attempts",
                                             "registration throttled; retry in a minute");
            }
            const std::string hash = auth::hash_password(password, pw_params);
            // In 'approval' mode new accounts wait for an admin before they can sign in.
            bool approved = true;
            auto mode_rows = co_await pool.query(
                "SELECT value #>> '{}' FROM settings WHERE key = 'registration_mode'");
            if (!mode_rows.rows.empty() && mode_rows.rows[0].cells[0].has_value() &&
                *mode_rows.rows[0].cells[0] == "approval") {
                approved = false;
            }
            auth::user user;
            try {
                user =
                    co_await auth::create_user(pool, username, email.value_or(""), hash, approved);
            } catch (const db::error& err) {
                if (err.sqlstate() == "23505") {
                    co_return http::make_problem(
                        http::status::conflict,
                        email.has_value() && err.what() != nullptr &&
                                std::string_view{err.what()}.find("users_local_email_idx") !=
                                    std::string_view::npos
                            ? "Email already registered"
                            : "Username already taken");
                }
                throw;
            }
            auto out = user_json(user);
            out.as_object()["approved"] = approved;
            co_return http::make_json(http::status::created, out);
        });

    routes.add(
        http::verb::post, "/api/v1/auth/login",
        [&pool, throttled](const request& req, const std::map<std::string, std::string>&)
            -> http::net::awaitable<response> {
            const auto body = http::require_object(req);
            std::string username = http::require_string(body, "username");
            std::string password = http::require_string(body, "password");
            if (throttled("login", username)) {
                co_return http::make_problem(http::status::too_many_requests, "Too many attempts",
                                             "login throttled; retry in a minute");
            }
            // Lockout: 3 consecutive failures lock the email for 3 minutes.
            // The counter resets when the lock is set, so after it expires a
            // fresh run of 3 failures is needed to relock.
            auto lock =
                co_await pool.query("SELECT (locked_until > now())::int::text FROM login_throttles "
                                    "WHERE subject = $1",
                                    {username});
            if (!lock.rows.empty() && lock.rows[0].cells[0].has_value() &&
                *lock.rows[0].cells[0] == "1") {
                co_return http::make_problem(http::status::too_many_requests, "Account locked",
                                             "too many failed logins; retry in a few minutes");
            }
            const auto record = co_await auth::find_user_by_username(pool, username);
            const std::string& hash = record.has_value() ? record->pass_hash : dummy_hash();
            const bool verified = auth::verify_password(password, hash);
            if (!record.has_value() || !verified) {
                co_await pool.query(
                    "INSERT INTO login_throttles (subject, failed) VALUES ($1, 1) "
                    "ON CONFLICT (subject) DO UPDATE SET "
                    "failed = CASE WHEN login_throttles.failed + 1 >= 3 THEN 0 "
                    "             ELSE login_throttles.failed + 1 END, "
                    "locked_until = CASE WHEN login_throttles.failed + 1 >= 3 "
                    "                        THEN now() + interval '3 minutes' "
                    "                        ELSE login_throttles.locked_until END, "
                    "updated_at = now()",
                    {username});
                co_return http::make_problem(http::status::unauthorized, "Invalid credentials");
            }
            if (!record->approved) {
                co_return http::make_problem(
                    http::status::forbidden, "Account pending approval",
                    "Your account is waiting for an administrator to approve it.");
            }
            co_await pool.query("DELETE FROM login_throttles WHERE subject = $1", {username});
            const auto token = co_await auth::issue_session(pool, record->u.id, kSessionTtl);
            co_return http::make_json(
                http::status::ok, json::object{{"token", token}, {"user", user_json(record->u)}});
        });

    routes.add(
        http::verb::get, "/api/v1/me",
        [&pool](const request& req,
                const std::map<std::string, std::string>&) -> http::net::awaitable<response> {
            const auto token = bearer_token(req);
            if (!token.has_value()) {
                co_return http::make_problem(http::status::unauthorized, "Missing bearer token");
            }
            const auto user = co_await auth::resolve_session(pool, *token);
            if (!user.has_value()) {
                co_return http::make_problem(http::status::unauthorized,
                                             "Invalid or expired session");
            }
            co_return http::make_json(http::status::ok, user_json(*user));
        });

    routes.add(
        http::verb::post, "/api/v1/auth/logout",
        [&pool](const request& req,
                const std::map<std::string, std::string>&) -> http::net::awaitable<response> {
            const auto token = bearer_token(req);
            if (!token.has_value()) {
                co_return http::make_problem(http::status::unauthorized, "Missing bearer token");
            }
            co_await auth::revoke_session(pool, *token);
            response res{http::status::no_content, 11};
            res.prepare_payload();
            co_return res;
        });

    routes.add(http::verb::post, "/api/v1/auth/password",
               [&pool, pw_params](const request& req, const std::map<std::string, std::string>&)
                   -> http::net::awaitable<response> {
                   const auto token = bearer_token(req);
                   const auto actor = co_await auth::resolve_session(pool, token.value_or(""));
                   if (!actor.has_value()) {
                       co_return http::make_problem(http::status::unauthorized,
                                                    "Invalid or expired session");
                   }
                   const auto body = http::require_object(req);
                   const auto current = http::require_string(body, "current");
                   const auto next = http::require_string(body, "next");
                   if (next.size() < 8 || next.size() > 1024) {
                       co_return http::make_problem(http::status::bad_request, "Invalid password",
                                                    "password must be 8..1024 characters");
                   }
                   const auto record = co_await auth::find_user_by_username(pool, actor->username);
                   if (!record.has_value() || !auth::verify_password(current, record->pass_hash)) {
                       co_return http::make_problem(http::status::unauthorized,
                                                    "Current password is wrong");
                   }
                   co_await auth::replace_password(
                       pool, actor->id, auth::hash_password(next, pw_params), token.value_or(""));
                   response res{http::status::no_content, 11};
                   res.prepare_payload();
                   co_return res;
               });

    routes.add(
        http::verb::get, "/api/v1/admin/ping",
        [&pool](const request& req,
                const std::map<std::string, std::string>&) -> http::net::awaitable<response> {
            const auto token = bearer_token(req);
            if (!token.has_value()) {
                co_return http::make_problem(http::status::unauthorized, "Missing bearer token");
            }
            const auto user = co_await auth::resolve_session(pool, *token);
            if (!user.has_value()) {
                co_return http::make_problem(http::status::unauthorized,
                                             "Invalid or expired session");
            }
            if (user->role != "admin") {
                co_return http::make_problem(http::status::forbidden, "Forbidden",
                                             "admin role required");
            }
            co_return http::make_json(http::status::ok,
                                      json::object{{"pong", true}, {"user", user->id}});
        });
}

void wire_ops_routes(http::router& routes, db::pool& pool, http::registry& metrics) {
    routes.add(http::verb::get, "/healthz",
               [&pool](const request&, const std::map<std::string, std::string>&)
                   -> http::net::awaitable<response> {
                   try {
                       co_await pool.query("SELECT 1");
                   } catch (const std::exception&) {
                       co_return http::make_problem(http::status::service_unavailable,
                                                    "Database unavailable");
                   }
                   response res{http::status::ok, 11};
                   res.set(http::field::content_type, "text/plain");
                   res.body() = "ok";
                   res.prepare_payload();
                   co_return res;
               });

    routes.add(http::verb::get, "/metrics",
               [&metrics](const request&, const std::map<std::string, std::string>&)
                   -> http::net::awaitable<response> {
                   response res{http::status::ok, 11};
                   res.set(http::field::content_type, "text/plain; version=0.0.4");
                   res.body() = metrics.render();
                   res.prepare_payload();
                   co_return res;
               });
}

} // namespace etherd
