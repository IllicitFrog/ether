#include "ether/auth/sessions.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <mutex>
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

// Columns 0..4 are always: id, username, email, role, must_change_password
// ("0"/"1"); callers may append more columns after that.
user parse_user(const db::row& row) {
    return user{.id = *row.cells.at(0),
                .username = *row.cells.at(1),
                .email = row.cells.at(2).value_or(""),
                .role = *row.cells.at(3),
                .must_change_password = row.cells.at(4).value_or("0") == "1"};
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

net::awaitable<user> create_user(db::pool& pool, std::string_view username, std::string_view email,
                                 std::string_view pass_hash, bool approved,
                                 bool must_change_password, std::string_view domain) {
    // Named locals: gcc's -Wdangling-pointer misfires on the braced params
    // temporary inside this coroutine (frame analysis, not a real dangle).
    const std::vector<std::optional<std::string>> params = {std::string{username},
                                                            std::string{email},
                                                            std::string{pass_hash},
                                                            approved ? "true" : "false",
                                                            must_change_password ? "true" : "false",
                                                            std::string{domain}};
    const auto res = co_await pool.query(
        "INSERT INTO users (username, email, pass_hash, approved, must_change_password, domain) "
        "VALUES ($1, NULLIF($2, ''), $3, $4, $5, $6) "
        "RETURNING id::text, username::text, email::text, role::text, "
        "must_change_password::int::text",
        params);
    if (res.rows.size() != 1) {
        throw std::runtime_error{"create_user: unexpected result set"};
    }
    co_return parse_user(res.rows[0]);
}

net::awaitable<std::optional<user_record>> find_user_by_username(db::pool& pool,
                                                                 std::string_view username) {
    const auto res =
        co_await pool.query("SELECT id::text, username::text, email::text, role::text, "
                            "must_change_password::int::text, pass_hash, approved::int::text "
                            "FROM users WHERE username = $1 AND domain = '' "
                            "AND NOT disabled AND deleted_at IS NULL",
                            {std::string{username}});
    if (res.rows.empty()) {
        co_return std::nullopt;
    }
    auto found = parse_user(res.rows[0]);
    const bool approved = res.rows[0].cells.size() < 7 || res.rows[0].cells[6].value_or("1") == "1";
    co_return user_record{
        .u = std::move(found), .pass_hash = *res.rows[0].cells.at(5), .approved = approved};
}

namespace {

// 30s cache behind read_session_policy. The writers (repo.cpp settings
// domain) invalidate via invalidate_session_policy_cache on write.
std::mutex policy_mu;
std::optional<session_policy> policy_cache;
std::chrono::steady_clock::time_point policy_fetched_at{};

} // namespace

net::awaitable<session_policy> read_session_policy(db::pool& pool) {
    // Every authenticated request reads this; the cache caps it at one
    // settings query per 30s, and writers invalidate to keep changes instant.
    {
        const std::lock_guard lock{policy_mu};
        if (policy_cache.has_value() &&
            std::chrono::steady_clock::now() - policy_fetched_at < std::chrono::seconds{30}) {
            co_return *policy_cache;
        }
    }
    session_policy policy;
    auto rows = co_await pool.query("SELECT key, value #>> '{}' FROM settings "
                                    "WHERE key IN ('session_ttl_days', 'session_sliding')");
    for (const auto& row : rows.rows) {
        if (!row.cells[0].has_value() || !row.cells[1].has_value()) {
            continue;
        }
        const std::string& key = *row.cells[0];
        const std::string& val = *row.cells[1];
        if (key == "session_ttl_days") {
            try {
                const int days = std::stoi(val);
                if (days >= 1 && days <= 365) {
                    policy.ttl = std::chrono::seconds{days * 24 * 3600};
                }
            } catch (const std::exception&) {
            }
        } else if (key == "session_sliding" && (val == "true" || val == "false")) {
            policy.sliding = val == "true";
        }
    }
    {
        const std::lock_guard lock{policy_mu};
        policy_cache = policy;
        policy_fetched_at = std::chrono::steady_clock::now();
    }
    co_return policy;
}

void invalidate_session_policy_cache() {
    const std::lock_guard lock{policy_mu};
    policy_cache.reset();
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
        co_await pool.query("SELECT u.id::text, u.username::text, u.email::text, u.role::text, "
                            "u.must_change_password::int::text "
                            "FROM sessions s JOIN users u ON u.id = s.user_id "
                            "WHERE s.token_hash = $1 AND s.expires_at > now() "
                            "AND NOT u.disabled AND u.approved AND u.deleted_at IS NULL",
                            {sha256_hex(token)});
    if (res.rows.empty()) {
        co_return std::nullopt;
    }
    // Presence rides the freshest session activity, and — only when the admin
    // turned sliding on — the expiry slides a full TTL out, making the real
    // deadline "ttl since last use". Sliding off (the default) keeps the
    // expiry fixed at login: no eternal tokens. Throttled to one write per
    // half minute so hot request loops (sync passes, polls) do not spam.
    const auto policy = co_await read_session_policy(pool);
    (void)co_await pool.query(
        "UPDATE sessions SET last_used_at = now(), "
        "expires_at = CASE WHEN $2::bool THEN now() + ($3::bigint * interval '1 second') "
        "ELSE expires_at END "
        "WHERE token_hash = $1 "
        "AND (last_used_at IS NULL OR last_used_at < now() - interval '30 seconds')",
        {sha256_hex(token), policy.sliding ? std::string{"true"} : std::string{"false"},
         std::to_string(policy.ttl.count())});
    co_return parse_user(res.rows[0]);
}

net::awaitable<bool> revoke_session(db::pool& pool, std::string_view token) {
    const auto res =
        co_await pool.query("DELETE FROM sessions WHERE token_hash = $1", {sha256_hex(token)});
    co_return res.affected > 0;
}

net::awaitable<bool> replace_password(db::pool& pool, std::string_view user_id,
                                      std::string_view new_pass_hash, std::string_view keep_token) {
    co_await pool.query(
        "UPDATE users SET pass_hash = $2, must_change_password = false WHERE id = $1::uuid",
        {std::string{user_id}, std::string{new_pass_hash}});
    // Drop other sessions; the caller keeps the token it presented.
    co_await pool.query("DELETE FROM sessions WHERE user_id = $1::uuid AND token_hash <> $2",
                        {std::string{user_id}, sha256_hex(keep_token)});
    auto left =
        co_await pool.query("SELECT 1 FROM users WHERE id = $1::uuid", {std::string{user_id}});
    co_return !left.rows.empty();
}

net::awaitable<int> prune_expired_sessions(db::pool& pool) {
    // Plain DELETE (no RETURNING): the driver's affected count is only
    // reliable without a returning clause.
    const auto res = co_await pool.query("DELETE FROM sessions WHERE expires_at < now()");
    co_return static_cast<int>(res.affected);
}

net::awaitable<std::optional<user>> ensure_default_admin(db::pool& pool,
                                                         std::string_view pass_hash) {
    const auto existing = co_await pool.query("SELECT 1 FROM users LIMIT 1");
    if (!existing.rows.empty()) {
        co_return std::nullopt;
    }
    auto admin = co_await create_user(pool, "admin", "admin@ether.local", pass_hash, true, true);
    co_await pool.query("UPDATE users SET role = 'admin' WHERE id = $1::uuid", {admin.id});
    admin.role = "admin";
    co_return admin;
}

} // namespace ether::auth
