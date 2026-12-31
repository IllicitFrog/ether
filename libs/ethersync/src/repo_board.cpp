// Board domain: threads, replies, locks and two-level categories for
// board spaces.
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

namespace {

board_post parse_post(const db::row& row) {
    board_post post;
    post.id = *row.cells[0];
    post.parent_id =
        row.cells[1].has_value() ? std::optional<std::string>{*row.cells[1]} : std::nullopt;
    post.author = *row.cells[2];
    post.title = *row.cells[3];
    post.body = *row.cells[4];
    post.created_at = *row.cells[5];
    post.edited_at =
        row.cells[6].has_value() ? std::optional<std::string>{*row.cells[6]} : std::nullopt;
    post.cover_node_id = row.cells.size() > 7 && row.cells[7].has_value()
                             ? std::optional<std::string>{*row.cells[7]}
                             : std::nullopt;
    post.pinned_at = row.cells.size() > 8 && row.cells[8].has_value()
                         ? std::optional<std::string>{*row.cells[8]}
                         : std::nullopt;
    post.category_id = row.cells.size() > 9 && row.cells[9].has_value()
                           ? std::optional<std::string>{*row.cells[9]}
                           : std::nullopt;
    post.locked_at = row.cells.size() > 10 && row.cells[10].has_value()
                         ? std::optional<std::string>{*row.cells[10]}
                         : std::nullopt;
    return post;
}

constexpr auto kPostColumns = "id::text, parent_id::text, author, title, body, "
                              "created_at::text, edited_at::text, cover_node_id::text, "
                              "pinned_at::text, category_id::text, locked_at::text";
const std::string kPostSelect = std::string{"SELECT "} + kPostColumns + " FROM board_posts ";

} // namespace

net::awaitable<std::vector<board_post>> list_posts(db::pool& pool, const auth::user& actor,
                                                   std::string_view sid) {
    const access_role role = co_await role_on_space(pool, actor, sid);
    if (role < access_role::viewer) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    const bool space_owner = can_manage(role, actor);
    auto rows = co_await pool.query(
        std::string{kPostSelect} +
            "WHERE space_id = $1::uuid "
            "ORDER BY (parent_id IS NULL AND pinned_at IS NOT NULL) DESC, created_at LIMIT 500",
        {std::string{sid}});
    std::vector<board_post> out;
    for (const auto& row : rows.rows) {
        auto post = parse_post(row);
        post.can_delete = space_owner || post.author == actor.username;
        post.can_edit = post.author == actor.username;
        // Threads only: a reply's place is inside its thread, however the
        // viewer ranks. Locking follows the same shape: the author holds their
        // own thread's discussion, the owner holds the whole board.
        post.can_pin = space_owner && !post.parent_id.has_value();
        post.can_lock =
            (space_owner || post.author == actor.username) && !post.parent_id.has_value();
        post.can_move = space_owner && !post.parent_id.has_value();
        out.push_back(std::move(post));
    }
    co_return out;
}

net::awaitable<board_post> create_post(db::pool& pool, const auth::user& actor,
                                       std::string_view sid, std::string_view title,
                                       std::string_view body,
                                       const std::optional<std::string>& parent_id,
                                       const std::optional<std::string>& cover_node_id,
                                       const std::optional<std::string>& category_id) {
    if ((co_await role_on_space(pool, actor, sid)) < access_role::editor) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    if (body.empty() || body.size() > 32 * 1024) {
        throw http::http_error{http::status::bad_request, "Invalid post",
                               "body must be 1..32768 characters"};
    }
    std::string title_text{title};
    if (title_text.size() > 200) {
        throw http::http_error{http::status::bad_request, "Invalid post",
                               "title must be at most 200 characters"};
    }
    if (parent_id.has_value()) {
        auto parent = co_await pool.query(
            "SELECT locked_at FROM board_posts WHERE id = $1::uuid AND space_id = $2::uuid "
            "AND parent_id IS NULL",
            {*parent_id, std::string{sid}});
        if (parent.rows.empty()) {
            throw http::http_error{http::status::bad_request, "Invalid post",
                                   "replies must reference a thread in this space"};
        }
        // A lock freezes discussion for everyone, the locker included; unlock
        // to continue the thread.
        if (parent.rows[0].cells[0].has_value()) {
            throw http::http_error{http::status::forbidden, "Thread is locked",
                                   "no new replies — the thread was locked"};
        }
        if (category_id.has_value()) {
            throw http::http_error{http::status::bad_request, "Invalid post",
                                   "only threads carry a category"};
        }
    } else if (title_text.empty()) {
        throw http::http_error{http::status::bad_request, "Invalid post", "title is required"};
    }
    // Cover images live in the board space's node tree, like embedded images.
    if (cover_node_id.has_value()) {
        auto cover =
            co_await pool.query("SELECT 1 FROM nodes WHERE id = $1::uuid AND space_id = $2::uuid "
                                "AND deleted_at IS NULL AND is_dir = false",
                                {*cover_node_id, std::string{sid}});
        if (cover.rows.empty()) {
            throw http::http_error{http::status::bad_request, "Invalid post",
                                   "cover_node_id must be a file node in this space"};
        }
    }
    if (category_id.has_value()) {
        auto category = co_await pool.query("SELECT 1 FROM board_categories WHERE id = $1::uuid "
                                            "AND space_id = $2::uuid",
                                            {*category_id, std::string{sid}});
        if (category.rows.empty()) {
            throw http::http_error{http::status::bad_request, "Invalid post",
                                   "category_id must be a category of this space"};
        }
    }
    auto rows = co_await pool.query(
        "INSERT INTO board_posts (space_id, parent_id, author, title, body, cover_node_id, "
        "category_id) "
        "VALUES ($1::uuid, $2::uuid, $3, $4, $5, $6::uuid, $7::uuid) "
        "RETURNING " +
            std::string{kPostColumns},
        {std::string{sid}, parent_id, actor.username, title_text, std::string{body}, cover_node_id,
         category_id});
    auto post = parse_post(rows.rows[0]);
    post.can_delete = true;
    post.can_edit = true;
    const bool owner_here = can_manage(co_await role_on_space(pool, actor, sid), actor);
    post.can_pin = owner_here && !post.parent_id.has_value();
    post.can_lock = (owner_here || post.author == actor.username) && !post.parent_id.has_value();
    post.can_move = owner_here && !post.parent_id.has_value();
    // Notify everyone with access to the space except the author.
    {
        const std::string sid_text{sid};
        auto space_row =
            co_await pool.query("SELECT name FROM spaces WHERE id = $1::uuid", {sid_text});
        const std::string space_name =
            space_row.rows.empty() ? std::string{"a space"} : *space_row.rows[0].cells[0];
        auto watchers = co_await pool.query(
            "SELECT DISTINCT uid FROM ("
            "  SELECT principal_id::text AS uid FROM grants "
            "  WHERE space_id = $1::uuid AND principal_type = 'user'"
            "  UNION"
            "  SELECT gm.user_id::text FROM group_members gm "
            "  JOIN grants g ON g.principal_type = 'group' AND g.principal_id = gm.group_id "
            "  WHERE g.space_id = $1::uuid"
            ") u WHERE uid <> $2::text",
            {sid_text, actor.id});
        std::vector<std::string> watcher_ids;
        watcher_ids.reserve(watchers.rows.size());
        for (const auto& row : watchers.rows) {
            watcher_ids.push_back(*row.cells[0]);
        }
        co_await notify_users(pool, watcher_ids, "board",
                              (parent_id.has_value() ? "New reply in " : "New thread in ") +
                                  space_name,
                              title_text, "#/s/" + sid_text, sid_text);
    }
    co_return post;
}

net::awaitable<board_post> update_post(db::pool& pool, const auth::user& actor,
                                       std::string_view sid, std::string_view pid,
                                       std::string_view body) {
    if ((co_await role_on_space(pool, actor, sid)) < access_role::editor) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    if (body.empty() || body.size() > 32 * 1024) {
        throw http::http_error{http::status::bad_request, "Invalid post",
                               "body must be 1..32768 characters"};
    }
    // Editing is the author's privilege alone — even the space owner may not
    // rewrite someone else's words.
    const std::string pid_text{pid}, sid_text{sid}, body_text{body}, who{actor.username};
    auto rows =
        co_await pool.query("UPDATE board_posts SET body = $3, edited_at = now() "
                            "WHERE id = $1::uuid AND space_id = $2::uuid AND author = $4::text "
                            "RETURNING " +
                                std::string{kPostColumns},
                            {pid_text, sid_text, body_text, who});
    if (rows.rows.empty()) {
        auto exists = co_await pool.query(
            "SELECT 1 FROM board_posts WHERE id = $1::uuid AND space_id = $2::uuid",
            {std::string{pid}, std::string{sid}});
        if (exists.rows.empty()) {
            throw http::http_error{http::status::not_found, "Post not found"};
        }
        throw http::http_error{http::status::forbidden, "Forbidden", "not your post"};
    }
    auto post = parse_post(rows.rows[0]);
    post.can_delete = true;
    post.can_edit = true;
    const bool owner_here = can_manage(co_await role_on_space(pool, actor, sid), actor);
    post.can_pin = owner_here && !post.parent_id.has_value();
    post.can_lock = (owner_here || post.author == actor.username) && !post.parent_id.has_value();
    post.can_move = owner_here && !post.parent_id.has_value();
    co_return post;
}

net::awaitable<void> delete_post(db::pool& pool, const auth::user& actor, std::string_view sid,
                                 std::string_view pid) {
    const access_role role = co_await role_on_space(pool, actor, sid);
    if (role < access_role::viewer) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    // Author, space owner or admin; a thread deletion cascades to its replies.
    auto rows = co_await pool.query(
        "DELETE FROM board_posts WHERE id = $1::uuid AND space_id = $2::uuid "
        "AND ($3 OR author = $4 OR $5) RETURNING 1",
        {std::string{pid}, std::string{sid}, role >= access_role::owner ? "true" : "false",
         actor.username, actor.role == "admin" ? "true" : "false"});
    if (rows.rows.empty()) {
        throw http::http_error{http::status::not_found, "Post not found"};
    }
    co_return;
}

net::awaitable<board_post> pin_post(db::pool& pool, const auth::user& actor, std::string_view sid,
                                    std::string_view pid, bool pinned) {
    const access_role role = co_await role_on_space(pool, actor, sid);
    if (!can_manage(role, actor)) {
        throw http::http_error{http::status::forbidden, "Forbidden",
                               "only the board's owner can pin threads"};
    }
    const std::string pid_text{pid}, sid_text{sid};
    // Threads only: a pin is about the thread's place on the board, and a
    // reply's place is inside its thread.
    // Named locals, not inline temporaries: gcc 15.1 ICEs (gimple_add_tmp_var)
    // on this coroutine otherwise; gcc 16 and clang are fine either way.
    const std::string pin_sql = "UPDATE board_posts SET pinned_at = CASE WHEN $3 THEN now() END "
                                "WHERE id = $1::uuid AND space_id = $2::uuid AND parent_id IS NULL "
                                "RETURNING " +
                                std::string{kPostColumns};
    const std::string pin_value = pinned ? "true" : "false";
    auto rows = co_await pool.query(pin_sql, {pid_text, sid_text, pin_value});
    if (rows.rows.empty()) {
        auto exists = co_await pool.query(
            "SELECT parent_id FROM board_posts WHERE id = $1::uuid AND space_id = $2::uuid",
            {pid_text, sid_text});
        if (exists.rows.empty()) {
            throw http::http_error{http::status::not_found, "Post not found"};
        }
        throw http::http_error{http::status::bad_request, "Invalid post",
                               "only threads can be pinned"};
    }
    auto post = parse_post(rows.rows[0]);
    post.can_delete = true;
    post.can_edit = post.author == actor.username;
    post.can_pin = true;
    post.can_lock = true; // pinning is owner-gated, and owners may always lock
    post.can_move = true;
    co_return post;
}

net::awaitable<board_post> lock_post(db::pool& pool, const auth::user& actor, std::string_view sid,
                                     std::string_view pid, bool locked) {
    // The thread's author owns its discussion; the board owner owns the board.
    auto post_row = co_await pool.query(
        "SELECT author FROM board_posts WHERE id = $1::uuid AND space_id = $2::uuid "
        "AND parent_id IS NULL",
        {std::string{pid}, std::string{sid}});
    if (post_row.rows.empty()) {
        auto exists = co_await pool.query(
            "SELECT 1 FROM board_posts WHERE id = $1::uuid AND space_id = $2::uuid",
            {std::string{pid}, std::string{sid}});
        if (exists.rows.empty()) {
            throw http::http_error{http::status::not_found, "Post not found"};
        }
        throw http::http_error{http::status::bad_request, "Invalid post",
                               "only threads can be locked"};
    }
    const bool space_owner = can_manage(co_await role_on_space(pool, actor, sid), actor);
    const bool is_author = *post_row.rows[0].cells[0] == actor.username;
    if (!space_owner && !is_author) {
        throw http::http_error{http::status::forbidden, "Forbidden",
                               "only the thread's author or the board's owner can lock it"};
    }
    // Named locals, not inline temporaries: the same gcc 15.1 ICE workaround
    // pin_post carries.
    const std::string lock_sql =
        "UPDATE board_posts SET locked_at = CASE WHEN $3 THEN now() END "
        "WHERE id = $1::uuid AND space_id = $2::uuid AND parent_id IS NULL RETURNING " +
        std::string{kPostColumns};
    const std::string lock_value = locked ? "true" : "false";
    auto rows = co_await pool.query(lock_sql, {std::string{pid}, std::string{sid}, lock_value});
    // Racing delete between the check above and the UPDATE: no row came
    // back, and indexing rows[0] then would be UB.
    if (rows.rows.empty()) {
        throw http::http_error{http::status::not_found, "Post not found"};
    }
    auto post = parse_post(rows.rows[0]);
    post.can_delete = space_owner || post.author == actor.username;
    post.can_edit = post.author == actor.username;
    post.can_pin = space_owner;
    post.can_lock = true;
    post.can_move = space_owner;
    co_return post;
}

net::awaitable<board_post> set_post_category(db::pool& pool, const auth::user& actor,
                                             std::string_view sid, std::string_view pid,
                                             const std::optional<std::string>& category_id) {
    const access_role role = co_await role_on_space(pool, actor, sid);
    if (!can_manage(role, actor)) {
        throw http::http_error{http::status::forbidden, "Forbidden",
                               "only the board's owner can move threads"};
    }
    if (category_id.has_value()) {
        auto category = co_await pool.query("SELECT 1 FROM board_categories WHERE id = $1::uuid "
                                            "AND space_id = $2::uuid",
                                            {*category_id, std::string{sid}});
        if (category.rows.empty()) {
            throw http::http_error{http::status::bad_request, "Invalid category",
                                   "category_id must be a category of this space"};
        }
    }
    const std::string move_sql =
        "UPDATE board_posts SET category_id = $3::uuid "
        "WHERE id = $1::uuid AND space_id = $2::uuid AND parent_id IS NULL RETURNING " +
        std::string{kPostColumns};
    auto rows = co_await pool.query(move_sql, {std::string{pid}, std::string{sid}, category_id});
    if (rows.rows.empty()) {
        auto exists = co_await pool.query(
            "SELECT 1 FROM board_posts WHERE id = $1::uuid AND space_id = $2::uuid",
            {std::string{pid}, std::string{sid}});
        if (exists.rows.empty()) {
            throw http::http_error{http::status::not_found, "Post not found"};
        }
        throw http::http_error{http::status::bad_request, "Invalid post",
                               "only threads can be moved"};
    }
    const bool space_owner = can_manage(role, actor);
    auto post = parse_post(rows.rows[0]);
    post.can_delete = space_owner || post.author == actor.username;
    post.can_edit = post.author == actor.username;
    post.can_pin = space_owner;
    post.can_lock = space_owner || post.author == actor.username;
    post.can_move = true;
    co_return post;
}

net::awaitable<std::vector<board_category>> list_categories(db::pool& pool, const auth::user& actor,
                                                            std::string_view sid) {
    if ((co_await role_on_space(pool, actor, sid)) < access_role::viewer) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    auto rows = co_await pool.query(
        "SELECT c.id::text, c.parent_id::text, c.name, c.position, "
        "count(p.id)::int AS threads "
        "FROM board_categories c "
        "LEFT JOIN board_posts p ON p.category_id = c.id AND p.parent_id IS NULL "
        "WHERE c.space_id = $1::uuid "
        "GROUP BY c.id, c.parent_id, c.name, c.position, c.created_at "
        "ORDER BY c.position, c.created_at",
        {std::string{sid}});
    std::vector<board_category> out;
    for (const auto& row : rows.rows) {
        board_category category;
        category.id = *row.cells[0];
        category.parent_id =
            row.cells[1].has_value() ? std::optional<std::string>{*row.cells[1]} : std::nullopt;
        category.name = *row.cells[2];
        category.position = std::stoi(*row.cells[3]);
        category.thread_count = std::stoi(*row.cells[4]);
        out.push_back(std::move(category));
    }
    co_return out;
}

net::awaitable<board_category> create_category(db::pool& pool, const auth::user& actor,
                                               std::string_view sid, std::string_view name,
                                               const std::optional<std::string>& parent_id) {
    const access_role role = co_await role_on_space(pool, actor, sid);
    if (!can_manage(role, actor)) {
        throw http::http_error{http::status::forbidden, "Forbidden",
                               "only the board's owner can manage categories"};
    }
    std::string name_text{name};
    if (name_text.empty() || name_text.size() > 80) {
        throw http::http_error{http::status::bad_request, "Invalid category",
                               "name must be 1..80 characters"};
    }
    if (parent_id.has_value()) {
        // Two levels, never deeper: a parent must itself be top-level.
        auto parent = co_await pool.query(
            "SELECT 1 FROM board_categories WHERE id = $1::uuid AND space_id = $2::uuid "
            "AND parent_id IS NULL",
            {*parent_id, std::string{sid}});
        if (parent.rows.empty()) {
            throw http::http_error{http::status::bad_request, "Invalid category",
                                   "parent_id must be a top-level category of this space"};
        }
    }
    auto rows =
        co_await pool.query("INSERT INTO board_categories (space_id, parent_id, name, position) "
                            "SELECT $1::uuid, $2::uuid, $3, "
                            "COALESCE(MAX(position), -1) + 1 FROM board_categories "
                            "WHERE space_id = $1::uuid AND parent_id IS NOT DISTINCT FROM $2::uuid "
                            "RETURNING id::text, parent_id::text, name, position",
                            {std::string{sid}, parent_id, name_text});
    board_category category;
    category.id = *rows.rows[0].cells[0];
    category.parent_id = rows.rows[0].cells[1].has_value()
                             ? std::optional<std::string>{*rows.rows[0].cells[1]}
                             : std::nullopt;
    category.name = *rows.rows[0].cells[2];
    category.position = std::stoi(*rows.rows[0].cells[3]);
    category.thread_count = 0;
    co_return category;
}

net::awaitable<board_category> rename_category(db::pool& pool, const auth::user& actor,
                                               std::string_view sid, std::string_view cid,
                                               std::string_view name) {
    const access_role role = co_await role_on_space(pool, actor, sid);
    if (!can_manage(role, actor)) {
        throw http::http_error{http::status::forbidden, "Forbidden",
                               "only the board's owner can manage categories"};
    }
    std::string name_text{name};
    if (name_text.empty() || name_text.size() > 80) {
        throw http::http_error{http::status::bad_request, "Invalid category",
                               "name must be 1..80 characters"};
    }
    auto rows = co_await pool.query("UPDATE board_categories SET name = $3 "
                                    "WHERE id = $1::uuid AND space_id = $2::uuid "
                                    "RETURNING id::text, parent_id::text, name, position",
                                    {std::string{cid}, std::string{sid}, name_text});
    if (rows.rows.empty()) {
        throw http::http_error{http::status::not_found, "Category not found"};
    }
    board_category category;
    category.id = *rows.rows[0].cells[0];
    category.parent_id = rows.rows[0].cells[1].has_value()
                             ? std::optional<std::string>{*rows.rows[0].cells[1]}
                             : std::nullopt;
    category.name = *rows.rows[0].cells[2];
    category.position = std::stoi(*rows.rows[0].cells[3]);
    auto threads = co_await pool.query(
        "SELECT count(*)::int FROM board_posts WHERE category_id = $1::uuid AND parent_id IS NULL",
        {std::string{cid}});
    category.thread_count = std::stoi(*threads.rows[0].cells[0]);
    co_return category;
}

net::awaitable<std::string> general_label(db::pool& pool, std::string_view sid) {
    auto rows = co_await pool.query(
        "SELECT general_label FROM board_prefs WHERE space_id = $1::uuid", {std::string{sid}});
    co_return rows.rows.empty() ? std::string{"General"} : std::string{*rows.rows[0].cells[0]};
}

net::awaitable<std::string> rename_general_label(db::pool& pool, const auth::user& actor,
                                                 std::string_view sid, std::string_view name) {
    const access_role role = co_await role_on_space(pool, actor, sid);
    if (!can_manage(role, actor)) {
        throw http::http_error{http::status::forbidden, "Forbidden",
                               "only the board's owner can manage categories"};
    }
    std::string name_text{name};
    if (name_text.empty() || name_text.size() > 80) {
        throw http::http_error{http::status::bad_request, "Invalid category",
                               "name must be 1..80 characters"};
    }
    auto rows = co_await pool.query("INSERT INTO board_prefs (space_id, general_label) "
                                    "VALUES ($1::uuid, $2) "
                                    "ON CONFLICT (space_id) DO UPDATE SET general_label = $2 "
                                    "RETURNING general_label",
                                    {std::string{sid}, name_text});
    co_return std::string{*rows.rows[0].cells[0]};
}

net::awaitable<void> delete_category(db::pool& pool, const auth::user& actor, std::string_view sid,
                                     std::string_view cid) {
    const access_role role = co_await role_on_space(pool, actor, sid);
    if (!can_manage(role, actor)) {
        throw http::http_error{http::status::forbidden, "Forbidden",
                               "only the board's owner can manage categories"};
    }
    // Threads fall back to General through the FK's ON DELETE SET NULL; a
    // deleted sub's threads move with it (CASCADE takes the sub first).
    auto rows = co_await pool.query(
        "DELETE FROM board_categories WHERE id = $1::uuid AND space_id = $2::uuid RETURNING 1",
        {std::string{cid}, std::string{sid}});
    if (rows.rows.empty()) {
        throw http::http_error{http::status::not_found, "Category not found"};
    }
    co_return;
}

} // namespace ether::sync
