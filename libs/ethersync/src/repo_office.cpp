// Office domain: WOPI tokens and document locks for the in-browser
// editor.
#include "ether/sync/repo.hpp"
#include "repo_shared.hpp"

#include <ether/http/problem.hpp>

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ether::sync {

namespace auth = ether::auth;
namespace db = ether::db;
namespace http = ether::http;

net::awaitable<std::string> mint_wopi_token(db::pool& pool, const auth::user& actor,
                                            std::string_view nid) {
    const node_info node = co_await get_node(pool, actor, nid); // throws 403 for strangers
    const bool can_write = (co_await role_on_node(pool, actor, node)) >= access_role::editor;
    const std::string raw = auth::new_session_token();
    co_await pool.query("DELETE FROM wopi_tokens WHERE expires_at <= now()");
    // 24 hours: the editor page bakes the token in at open and WOPI has no
    // re-auth, so a one-hour TTL made any longer session refuse to save.
    co_await pool.query(
        "INSERT INTO wopi_tokens (token_hash, user_id, node_id, can_write, expires_at) "
        "VALUES ($1, $2::uuid, $3::uuid, $4, now() + interval '24 hours')",
        {auth::sha256_hex(raw), actor.id, node.id, std::string{can_write ? "true" : "false"}});
    co_return raw;
}

net::awaitable<std::optional<wopi_grant>> resolve_wopi_token(db::pool& pool,
                                                             std::string_view raw_token) {
    auto rows = co_await pool.query(
        "SELECT w.node_id::text, w.can_write::int::text, u.id::text, u.username, u.role "
        "FROM wopi_tokens w JOIN users u ON u.id = w.user_id "
        "WHERE w.token_hash = $1 AND w.expires_at > now() "
        "AND NOT u.disabled AND u.approved AND u.deleted_at IS NULL",
        {auth::sha256_hex(raw_token)});
    if (rows.rows.empty()) {
        co_return std::nullopt;
    }
    const auto& c = rows.rows[0].cells;
    co_return wopi_grant{.user =
                             auth::user{.id = *c[2], .username = *c[3], .email = {}, .role = *c[4]},
                         .node_id = *c[0],
                         .can_write = *c[1] == "1"};
}

net::awaitable<std::optional<wopi_lock>> get_wopi_lock(db::pool& pool, std::string_view nid) {
    auto rows = co_await pool.query("SELECT lock_value, user_id::text FROM wopi_locks "
                                    "WHERE node_id = $1::uuid AND expires_at > now()",
                                    {std::string{nid}});
    if (rows.rows.empty()) {
        co_return std::nullopt;
    }
    co_return wopi_lock{.lock_value = *rows.rows[0].cells[0], .user_id = *rows.rows[0].cells[1]};
}

net::awaitable<void> set_wopi_lock(db::pool& pool, std::string_view nid, const wopi_lock& lock) {
    co_await pool.query("INSERT INTO wopi_locks (node_id, lock_value, user_id, expires_at) "
                        "VALUES ($1::uuid, $2, $3::uuid, now() + interval '30 minutes') "
                        "ON CONFLICT (node_id) DO UPDATE SET lock_value = $2, user_id = $3::uuid, "
                        "expires_at = now() + interval '30 minutes'",
                        {std::string{nid}, lock.lock_value, lock.user_id});
    co_return;
}

net::awaitable<void> clear_wopi_lock(db::pool& pool, std::string_view nid) {
    co_await pool.query("DELETE FROM wopi_locks WHERE node_id = $1::uuid", {std::string{nid}});
    co_return;
}

} // namespace ether::sync
