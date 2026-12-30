#include "ether/api/api.hpp"

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/json.hpp>
#include <boost/url.hpp>
#include <chrono>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <strings.h>

#include <ether/auth/http.hpp>
#include <ether/auth/sessions.hpp>
#include <ether/http/json.hpp>
#include <ether/http/problem.hpp>
#include <ether/http/rate_limit.hpp>

#include <algorithm>
#include <array>
#include <optional>
#include <random>

namespace etherd {

namespace http = ether::http;
namespace db = ether::db;
namespace auth = ether::auth;
namespace {

namespace json = boost::json;
using request = http::request;
using response = http::response;

json::value user_json(const auth::user& user) {
    return json::object{{"id", user.id},
                        {"username", user.username},
                        {"email", user.email},
                        {"role", user.role},
                        {"must_change_password", user.must_change_password}};
}

std::optional<std::string> bearer_token(const request& req) {
    return auth::bearer_token(req);
}

// Case-fold for throttle keys: usernames are citext, so Admin/admin/ADMIN
// are one account and must be one budget, not three.
std::string throttle_key(std::string_view username) {
    std::string out{username};
    for (char& c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

// Wrong-current-password budget for /api/v1/auth/password, per user.
constexpr std::size_t kPasswordAttemptsPerMin = 5;
// Live ws tickets at once; issue() prunes expired then drops oldest.
constexpr std::size_t kMaxOpenTickets = 4096;

// Small denylist of passwords every cracking rig tries first; checked
// case-insensitively at set time (register, change). Deliberately tiny —
// argon2 + length do the heavy lifting.
constexpr std::array<std::string_view, 40> kWeakPasswords{
    "password",  "password1",  "password12", "password123",  "password1234",  "passw0rd",
    "password!", "p@ssword",   "p@ssw0rd",   "12345678",     "123456789",     "1234567890",
    "12345678a", "1234qwer",   "qwer1234",   "qwerty123",    "qwertyuiop",    "aaaaaaaa",
    "abc12345",  "iloveyou1",  "admin123",   "admin1234",    "administrator", "letmein12",
    "welcome12", "welcome123", "monkey123",  "dragon123",    "master123",     "sunshine1",
    "princess1", "football1",  "baseball1",  "superman1",    "batman123",     "trustno11",
    "changeme1", "changeme12", "ether4life", "correcthorse",
};

bool weak_password(const std::string& password) {
    std::string lower;
    lower.reserve(password.size());
    for (const char c : password) {
        lower += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    for (const auto& weak : kWeakPasswords) {
        if (lower == weak) {
            return true;
        }
    }
    return false;
}

// Password policy for NEW passwords: configured minimum plus the denylist.
void validate_new_password(const std::string& password, unsigned min_len) {
    if (password.size() < min_len || password.size() > 1024) {
        throw http::http_error(http::status::bad_request, "Invalid password",
                               "password must be " + std::to_string(min_len) + "..1024 characters");
    }
    if (weak_password(password)) {
        throw http::http_error(http::status::bad_request, "Invalid password",
                               "that password is too common — pick something less guessable");
    }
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

std::string ws_tickets::issue(const std::string& user_id, bool calls) {
    std::string ticket(32, '\0');
    std::generate(ticket.begin(), ticket.end(),
                  [] { return static_cast<char>(std::random_device{}()); });
    std::string hex;
    hex.reserve(ticket.size() * 2);
    static constexpr char kHex[] = "0123456789abcdef";
    for (const auto byte : ticket) {
        hex += kHex[static_cast<unsigned char>(byte) >> 4];
        hex += kHex[static_cast<unsigned char>(byte) & 0x0f];
    }
    const std::lock_guard lock{mu_};
    // Bounded even under an authenticated flood: expired tickets go first,
    // then the oldest entries.
    const auto now = std::chrono::steady_clock::now();
    if (open_.size() >= kMaxOpenTickets) {
        for (auto it = open_.begin(); it != open_.end();) {
            it = it->second.expires < now ? open_.erase(it) : std::next(it);
        }
    }
    while (open_.size() >= kMaxOpenTickets) {
        open_.erase(open_.begin());
    }
    open_[hex] = {
        open_ticket{.user_id = user_id,
                    .calls = calls,
                    .expires = std::chrono::steady_clock::now() + std::chrono::seconds{30}}};
    return hex;
}

std::optional<std::pair<std::string, bool>> ws_tickets::consume(const std::string& ticket) {
    const std::lock_guard lock{mu_};
    if (const auto it = open_.find(ticket); it != open_.end()) {
        if (std::chrono::steady_clock::now() < it->second.expires) {
            const open_ticket entry = it->second;
            open_.erase(it);
            return std::make_pair(entry.user_id, entry.calls);
        }
        open_.erase(it);
    }
    return std::nullopt;
}

void wire_api_routes(http::router& routes, db::pool& pool, const auth::password_params& pw_params,
                     const auth_limits& limits, std::shared_ptr<ws_tickets> tickets) {
    // Per-username brute-force throttle shared by both auth endpoints.
    const auto limiter = std::make_shared<http::rate_limiter>();
    constexpr auto kWindow = std::chrono::seconds{60};
    auto throttled = [limiter, limits, kWindow](std::string_view what, const std::string& email) {
        const std::size_t budget = what == "login" ? limits.login_per_min : limits.register_per_min;
        return !limiter->allow(std::string{what} + ":" + email, budget, kWindow);
    };
    auto pw_throttled = [limiter, kWindow](const std::string& user_id) {
        return !limiter->allow("pwchange:" + user_id, kPasswordAttemptsPerMin, kWindow);
    };
    // Per-IP layer: stops credential stuffing that rotates usernames to duck
    // the per-username budgets. Wide enough for a household behind a NAT.
    auto ip_throttled = [limiter, kWindow](const std::string& addr, std::size_t budget) {
        return !limiter->allow("ip:" + addr, budget, kWindow);
    };

    // Accounts flagged must_change_password (boot-seeded admin, admin resets)
    // may do nothing but rotate their password. Enforced centrally so no
    // route can forget the check — on the normalized path, the same form
    // route matching uses, so "//api/v1/..." cannot skip the prefix.
    routes.use([&pool](const request& req) -> http::net::awaitable<std::optional<response>> {
        const std::string path = http::router::normalized_path(req);
        if (!path.starts_with("/api/v1/")) {
            co_return std::nullopt;
        }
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
        [&pool, pw_params, throttled, ip_throttled,
         limits](const request& req,
                 const std::map<std::string, std::string>&) -> http::net::awaitable<response> {
            const auto body = http::require_object(req);
            std::string username = http::require_string(body, "username");
            std::optional<std::string> email;
            if (const auto* value = body.if_contains("email");
                value != nullptr && value->is_string() && !value->get_string().empty()) {
                email = std::string{value->get_string()};
            }
            std::string password = http::require_string(body, "password");
            if (!limits.open_registration) {
                co_return http::make_problem(http::status::forbidden, "Registration closed",
                                             "this server is not accepting new signups");
            }
            validate_signup(username, email, password);
            validate_new_password(password, limits.min_password_len);
            const auto remote = std::string{req["X-Ether-Remote-Addr"]};
            if (!remote.empty() && ip_throttled(remote, limits.register_per_min * 6)) {
                co_return http::make_problem(http::status::too_many_requests, "Too many attempts",
                                             "registration throttled; retry in a minute");
            }
            if (throttled("register", throttle_key(username))) {
                co_return http::make_problem(http::status::too_many_requests, "Too many attempts",
                                             "registration throttled; retry in a minute");
            }
            // argon2 runs on the pool's worker threads: a hash on the io
            // thread stalls every open connection for its full duration.
            const std::string hash = co_await http::net::co_spawn(
                pool.worker_executor(),
                [&]() -> http::net::awaitable<std::string> {
                    co_return auth::hash_password(password, pw_params);
                },
                http::net::use_awaitable);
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
        [&pool, throttled, ip_throttled,
         limits](const request& req,
                 const std::map<std::string, std::string>&) -> http::net::awaitable<response> {
            const auto body = http::require_object(req);
            std::string username = http::require_string(body, "username");
            std::string password = http::require_string(body, "password");
            // The username keys the rate limiter and the login_throttles row:
            // uncapped, every failed attempt pins its full body size in a
            // std::map node until 10k entries evict. Register validates to 32;
            // login must bound it before anything keys on it.
            if (username.size() > 64 || password.size() > 1024) {
                co_return http::make_problem(http::status::bad_request, "Invalid credentials",
                                             "username or password exceeds the length limit");
            }
            // citext: every case variant resolves to one account, so the
            // budgets and the lockout counter must be case-folded or an
            // attacker rotates through them forever.
            const std::string subject = throttle_key(username);
            const auto remote = std::string{req["X-Ether-Remote-Addr"]};
            if (!remote.empty() && ip_throttled(remote, limits.login_per_min * 3)) {
                co_return http::make_problem(http::status::too_many_requests, "Too many attempts",
                                             "login throttled; retry in a minute");
            }
            if (throttled("login", subject)) {
                co_return http::make_problem(http::status::too_many_requests, "Too many attempts",
                                             "login throttled; retry in a minute");
            }
            // Lockout: 5 consecutive failures lock the account; each lockout
            // episode lasts longer than the last (1m, 5m, 30m, 2h — capped),
            // so repeated attacks stay annoying without a permanent kill
            // switch. A successful login resets counter and level.
            auto lock =
                co_await pool.query("SELECT (locked_until > now())::int::text FROM login_throttles "
                                    "WHERE subject = $1",
                                    {subject});
            if (!lock.rows.empty() && lock.rows[0].cells[0].has_value() &&
                *lock.rows[0].cells[0] == "1") {
                co_return http::make_problem(http::status::too_many_requests, "Account locked",
                                             "too many failed logins; retry in a few minutes");
            }
            const auto record = co_await auth::find_user_by_username(pool, username);
            const std::string& hash = record.has_value() ? record->pass_hash : dummy_hash();
            const bool verified = co_await http::net::co_spawn(
                pool.worker_executor(),
                [&]() -> http::net::awaitable<bool> {
                    co_return auth::verify_password(password, hash);
                },
                http::net::use_awaitable);
            if (!record.has_value() || !verified) {
                co_await pool.query(
                    "INSERT INTO login_throttles (subject, failed, lock_level) VALUES ($1, 1, 0) "
                    "ON CONFLICT (subject) DO UPDATE SET "
                    "failed = CASE WHEN login_throttles.failed + 1 >= 5 THEN 0 "
                    "             ELSE login_throttles.failed + 1 END, "
                    "lock_level = CASE WHEN login_throttles.failed + 1 >= 5 THEN "
                    "LEAST(login_throttles.lock_level + 1, 3) ELSE login_throttles.lock_level END, "
                    "locked_until = CASE WHEN login_throttles.failed + 1 >= 5 THEN now() + "
                    "(CASE login_throttles.lock_level WHEN 0 THEN interval '1 minute' "
                    " WHEN 1 THEN interval '5 minutes' WHEN 2 THEN interval '30 minutes' "
                    " ELSE interval '2 hours' END) ELSE login_throttles.locked_until END, "
                    "updated_at = now()",
                    {subject});
                co_return http::make_problem(http::status::unauthorized, "Invalid credentials");
            }
            if (!record->approved) {
                co_return http::make_problem(
                    http::status::forbidden, "Account pending approval",
                    "Your account is waiting for an administrator to approve it.");
            }
            // Success: full reset, including the escalation level.
            co_await pool.query("DELETE FROM login_throttles WHERE subject = $1", {subject});
            // The login window is the admin dial (session_ttl_days); sliding,
            // when on, extends it from resolve_session on every authed request.
            const auto policy = co_await auth::read_session_policy(pool);
            const auto token = co_await auth::issue_session(pool, record->u.id, policy.ttl);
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

    // One-time short-lived ticket for the events websocket: session tokens
    // stop riding in connection URLs (access logs, history).
    routes.add(http::verb::post, "/api/v1/ws-ticket",
               [&pool, tickets](const request& req, const std::map<std::string, std::string>&)
                   -> http::net::awaitable<response> {
                   const auto token = bearer_token(req);
                   const auto actor = co_await auth::resolve_session(pool, token.value_or(""));
                   if (!actor.has_value()) {
                       co_return http::make_problem(http::status::unauthorized,
                                                    "Invalid or expired session");
                   }
                   if (tickets == nullptr) {
                       co_return http::make_problem(http::status::service_unavailable,
                                                    "Tickets unavailable");
                   }
                   // Optional body: {"calls": true} declares a call-capable
                   // client (tray, phone). Web sessions default to false.
                   bool calls = false;
                   if (!req.body().empty()) {
                       boost::system::error_code ec;
                       const auto parsed = json::parse(req.body(), ec);
                       if (!ec && parsed.is_object()) {
                           if (const auto* flag = parsed.as_object().if_contains("calls");
                               flag != nullptr && flag->is_bool()) {
                               calls = flag->as_bool();
                           }
                       }
                   }
                   co_return http::make_json(
                       http::status::ok,
                       json::object{{"ticket", tickets->issue(actor->id, calls)}});
               });

    routes.add(http::verb::post, "/api/v1/auth/password",
               [&pool, pw_params, limits, pw_throttled](
                   const request& req,
                   const std::map<std::string, std::string>&) -> http::net::awaitable<response> {
                   const auto token = bearer_token(req);
                   const auto actor = co_await auth::resolve_session(pool, token.value_or(""));
                   if (!actor.has_value()) {
                       co_return http::make_problem(http::status::unauthorized,
                                                    "Invalid or expired session");
                   }
                   // Wrong-current attempts are budgeted: a stolen token must
                   // not get unlimited argon2 guesses at the owner's password.
                   if (pw_throttled(actor->id)) {
                       co_return http::make_problem(http::status::too_many_requests,
                                                    "Too many attempts",
                                                    "password change throttled; retry in a minute");
                   }
                   const auto body = http::require_object(req);
                   const auto current = http::require_string(body, "current");
                   const auto next = http::require_string(body, "next");
                   try {
                       validate_new_password(next, limits.min_password_len);
                   } catch (const http::http_error& err) {
                       co_return http::make_problem(err);
                   }
                   if (next.size() > 1024) {
                       co_return http::make_problem(http::status::bad_request, "Invalid password",
                                                    "password must be 8..1024 characters");
                   }
                   const auto record = co_await auth::find_user_by_username(pool, actor->username);
                   const bool verified =
                       record.has_value() &&
                       co_await http::net::co_spawn(
                           pool.worker_executor(),
                           [&]() -> http::net::awaitable<bool> {
                               co_return auth::verify_password(current, record->pass_hash);
                           },
                           http::net::use_awaitable);
                   if (!verified) {
                       co_return http::make_problem(http::status::unauthorized,
                                                    "Current password is wrong");
                   }
                   const std::string next_hash = co_await http::net::co_spawn(
                       pool.worker_executor(),
                       [&]() -> http::net::awaitable<std::string> {
                           co_return auth::hash_password(next, pw_params);
                       },
                       http::net::use_awaitable);
                   co_await auth::replace_password(pool, actor->id, next_hash, token.value_or(""));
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
