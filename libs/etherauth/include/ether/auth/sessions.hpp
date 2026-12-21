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
    std::string id{};
    std::string username{}; // unique per domain; the identity users see
    std::string email{};    // optional contact field; never a login name
    std::string role{};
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

// `email` may be empty. `domain` is '' for local accounts (legacy remote
// principals never carried a usable password).
net::awaitable<user> create_user(db::pool& pool, std::string_view username, std::string_view email,
                                 std::string_view pass_hash, bool approved = true,
                                 bool must_change_password = false, std::string_view domain = "");
net::awaitable<std::optional<user_record>> find_user_by_username(db::pool& pool,
                                                                 std::string_view username);
net::awaitable<std::string> issue_session(db::pool& pool, std::string_view user_id,
                                          std::chrono::seconds ttl);
net::awaitable<std::optional<user>> resolve_session(db::pool& pool, std::string_view token);
net::awaitable<bool> revoke_session(db::pool& pool, std::string_view token);
// Replaces the password hash and drops every session except `keep_token`
// (empty string revokes all). Returns false when the user vanished. A
// successful change clears must_change_password.
net::awaitable<bool> replace_password(db::pool& pool, std::string_view user_id,
                                      std::string_view new_pass_hash, std::string_view keep_token);
// Deletes expired session rows (logout and password changes do not remove
// them all); returns how many went. For the hourly retention sweep.
net::awaitable<int> prune_expired_sessions(db::pool& pool);

// Fresh-install bootstrap: when the users table is empty, seed the `admin`
// account (password "admin123", forced rotation on first login).
// Returns the seeded admin, or nullopt when users already exist.
net::awaitable<std::optional<user>> ensure_default_admin(db::pool& pool,
                                                         std::string_view pass_hash);

} // namespace ether::auth
