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
};

struct user_record {
    user u;
    std::string pass_hash;
};

// 32 random bytes, hex-encoded. Bearer form for the client; only the
// SHA-256 of this value is stored server-side.
std::string new_session_token();
std::string sha256_hex(std::string_view data);

net::awaitable<user> create_user(db::pool& pool, std::string_view email,
                                 std::string_view pass_hash);
net::awaitable<std::optional<user_record>> find_user_by_email(db::pool& pool,
                                                              std::string_view email);
net::awaitable<std::string> issue_session(db::pool& pool, std::string_view user_id,
                                          std::chrono::seconds ttl);
net::awaitable<std::optional<user>> resolve_session(db::pool& pool, std::string_view token);
net::awaitable<bool> revoke_session(db::pool& pool, std::string_view token);

} // namespace ether::auth
