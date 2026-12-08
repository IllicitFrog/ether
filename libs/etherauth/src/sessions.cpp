#include "ether/auth/sessions.hpp"

#include <array>
#include <cstddef>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <stdexcept>

namespace ether::auth {
namespace {

std::string to_hex(const std::uint8_t* data, std::size_t len) {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string out;
    out.reserve(len * 2);
    for (std::size_t i = 0; i < len; ++i) {
        out.push_back(kDigits[data[i] >> 4]);
        out.push_back(kDigits[data[i] & 0x0F]);
    }
    return out;
}

std::array<std::uint8_t, 32> random_bytes() {
    std::array<std::uint8_t, 32> buffer{};
    if (RAND_bytes(buffer.data(), static_cast<int>(buffer.size())) != 1) {
        throw std::runtime_error{"RAND_bytes failed"};
    }
    return buffer;
}

user parse_user(const db::row& row) {
    return user{.id = *row.cells.at(0), .email = *row.cells.at(1), .role = *row.cells.at(2)};
}

} // namespace

std::string new_session_token() {
    return to_hex(random_bytes().data(), 32);
}

std::string sha256_hex(std::string_view data) {
    unsigned char md[EVP_MAX_MD_SIZE];
    unsigned int len = 0;
    if (EVP_Digest(data.data(), data.size(), md, &len, EVP_sha256(), nullptr) != 1) {
        throw std::runtime_error{"EVP_Digest failed"};
    }
    return to_hex(md, len);
}

net::awaitable<user> create_user(db::pool& pool, std::string_view email,
                                 std::string_view pass_hash) {
    const auto res = co_await pool.query("INSERT INTO users (email, pass_hash) VALUES ($1, $2) "
                                         "RETURNING id::text, email::text, role::text",
                                         {std::string{email}, std::string{pass_hash}});
    if (res.rows.size() != 1) {
        throw std::runtime_error{"create_user: unexpected result set"};
    }
    co_return parse_user(res.rows[0]);
}

net::awaitable<std::optional<user_record>> find_user_by_email(db::pool& pool,
                                                              std::string_view email) {
    const auto res = co_await pool.query("SELECT id::text, email::text, role::text, pass_hash "
                                         "FROM users WHERE email = $1 AND NOT disabled",
                                         {std::string{email}});
    if (res.rows.empty()) {
        co_return std::nullopt;
    }
    auto found = parse_user(res.rows[0]);
    co_return user_record{.u = std::move(found), .pass_hash = *res.rows[0].cells.at(3)};
}

net::awaitable<std::string> issue_session(db::pool& pool, std::string_view user_id,
                                          std::chrono::seconds ttl) {
    const std::string token = new_session_token();
    co_await pool.query("INSERT INTO sessions (user_id, token_hash, expires_at) "
                        "VALUES ($1, $2, now() + ($3::bigint * interval '1 second'))",
                        {std::string{user_id}, sha256_hex(token), std::to_string(ttl.count())});
    co_return token;
}

net::awaitable<std::optional<user>> resolve_session(db::pool& pool, std::string_view token) {
    const auto res =
        co_await pool.query("SELECT u.id::text, u.email::text, u.role::text "
                            "FROM sessions s JOIN users u ON u.id = s.user_id "
                            "WHERE s.token_hash = $1 AND s.expires_at > now() AND NOT u.disabled",
                            {sha256_hex(token)});
    if (res.rows.empty()) {
        co_return std::nullopt;
    }
    co_return parse_user(res.rows[0]);
}

net::awaitable<bool> revoke_session(db::pool& pool, std::string_view token) {
    const auto res =
        co_await pool.query("DELETE FROM sessions WHERE token_hash = $1", {sha256_hex(token)});
    co_return res.affected > 0;
}

net::awaitable<bool> replace_password(db::pool& pool, std::string_view user_id,
                                      std::string_view new_pass_hash, std::string_view keep_token) {
    co_await pool.query("UPDATE users SET pass_hash = $2 WHERE id = $1::uuid",
                        {std::string{user_id}, std::string{new_pass_hash}});
    // Drop other sessions; the caller keeps the token it presented.
    co_await pool.query("DELETE FROM sessions WHERE user_id = $1::uuid AND token_hash <> $2",
                        {std::string{user_id}, sha256_hex(keep_token)});
    auto left =
        co_await pool.query("SELECT 1 FROM users WHERE id = $1::uuid", {std::string{user_id}});
    co_return !left.rows.empty();
}

} // namespace ether::auth
