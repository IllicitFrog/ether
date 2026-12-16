// Notifications domain: listing, unread counts, read-marking and manual
// deletion.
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

net::awaitable<void> delete_notification(db::pool& pool, const auth::user& actor,
                                         std::string_view id) {
    auto rows = co_await pool.query(
        "DELETE FROM notifications WHERE id = $1::uuid AND user_id = $2::uuid RETURNING 1",
        params_of(std::string{id}, actor.id));
    if (rows.rows.empty()) {
        throw http::http_error{http::status::not_found, "Notification not found"};
    }
    co_return;
}

net::awaitable<void> clear_notifications(db::pool& pool, const auth::user& actor) {
    co_await pool.query("DELETE FROM notifications WHERE user_id = $1::uuid", params_of(actor.id));
    co_return;
}

// Viewing a subject consumes the notifications about it.
net::awaitable<void> consume_notifications(db::pool& pool, const auth::user& actor,
                                           std::string_view kind, std::string_view subject_id) {
    co_await pool.query(
        "DELETE FROM notifications WHERE user_id = $1::uuid AND kind = $2 AND subject_id = $3",
        params_of(actor.id, std::string{kind}, std::string{subject_id}));
    co_return;
}

net::awaitable<std::vector<notification_row>> list_notifications(db::pool& pool,
                                                                 const auth::user& actor) {
    auto rows = co_await pool.query(
        "SELECT id::text, kind, title, body, link, (read_at IS NULL)::int::text, created_at::text "
        "FROM notifications WHERE user_id = $1::uuid ORDER BY created_at DESC LIMIT 100",
        params_of(actor.id));
    std::vector<notification_row> out;
    for (const auto& row : rows.rows) {
        out.push_back(notification_row{.id = *row.cells[0],
                                       .kind = *row.cells[1],
                                       .title = *row.cells[2],
                                       .body = *row.cells[3],
                                       .link = *row.cells[4],
                                       .unread = *row.cells[5] == "1",
                                       .created_at = *row.cells[6]});
    }
    co_return out;
}

net::awaitable<std::int64_t> unread_notification_count(db::pool& pool, const auth::user& actor) {
    auto rows = co_await pool.query(
        "SELECT count(*)::text FROM notifications WHERE user_id = $1::uuid AND read_at IS NULL",
        params_of(actor.id));
    co_return rows.rows.empty() ? 0 : std::stoll(*rows.rows[0].cells[0]);
}

net::awaitable<void> mark_notifications_read(db::pool& pool, const auth::user& actor) {
    co_await pool.query(
        "UPDATE notifications SET read_at = now() WHERE user_id = $1::uuid AND read_at IS NULL",
        params_of(actor.id));
    co_return;
}

} // namespace ether::sync
