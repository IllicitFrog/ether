#pragma once

#include <boost/asio/awaitable.hpp>
#include <chrono>
#include <optional>
#include <string>
#include <string_view>

#include <ether/db/pool.hpp>

namespace ether::auth {

namespace net = boost::asio;

struct user {
    std::string id;
    std::string email;
    std::string role;
    bool must_change_password{false};
};

struct user_record {
    user u;
    std::string pass_hash;
    bool approved{true};
};

// 32 random bytes, hex-encoded. Bearer form for the client; only the
// SHA-256 of this value is stored server-side.
std::string new_session_token();
std::string sha256_hex(std::string_view data);

net::awaitable<user> create_user(db::pool& pool, std::string_view email, std::string_view pass_hash,
                                 bool approved = true, bool must_change_password = false);
net::awaitable<std::optional<user_record>> find_user_by_email(db::pool& pool,
                                                              std::string_view email);
net::awaitable<std::string> issue_session(db::pool& pool, std::string_view user_id,
                                          std::chrono::seconds ttl);
net::awaitable<std::optional<user>> resolve_session(db::pool& pool, std::string_view token);
net::awaitable<bool> revoke_session(db::pool& pool, std::string_view token);
// Replaces the password hash and drops every session except `keep_token`
// (empty string revokes all). Returns false when the user vanished. A
// successful change clears must_change_password.
net::awaitable<bool> replace_password(db::pool& pool, std::string_view user_id,
                                      std::string_view new_pass_hash, std::string_view keep_token);

// Fresh-install bootstrap: when the users table is empty, seed
// admin@ether.local (password "admin", forced rotation on first login).
// Returns the seeded admin, or nullopt when users already exist.
net::awaitable<std::optional<user>> ensure_default_admin(db::pool& pool,
                                                         std::string_view pass_hash);

} // namespace ether::auth
