// Notes space domain: flat note cards (title + plain-text body), Keep-style.
// The space's discussion area rides board_posts and its routes, so this file
// covers the cards alone.
#include "ether/sync/repo.hpp"
#include "repo_shared.hpp"

#include <ether/http/problem.hpp>

#include <string>
#include <string_view>
#include <vector>

namespace ether::sync {

namespace auth = ether::auth;
namespace db = ether::db;
namespace http = ether::http;

namespace {

constexpr const char* kNoteColumns =
    "id::text, author, title, body, created_at::text, updated_at::text, "
    "(pinned_at IS NOT NULL)::int::text, COALESCE(edited_by, '')";

note parse_note(const db::row& row) {
    const auto& c = row.cells;
    return note{.id = *c[0],
                .author = *c[1],
                .title = *c[2],
                .body = *c[3],
                .created_at = *c[4],
                .updated_at = *c[5],
                .edited_by = c[7]->empty() ? std::nullopt : std::optional<std::string>{*c[7]},
                .pinned = *c[6] == "1",
                .can_delete = false,
                .can_edit = false,
                .can_pin = false};
}

// Titles and bodies carry the same limits everywhere a note is written.
void validate_note(const std::string& title, const std::string& body) {
    if (title.empty() || title.size() > 200) {
        throw http::http_error{http::status::bad_request, "Invalid note",
                               "title must be 1..200 characters"};
    }
    if (body.size() > 20000) {
        throw http::http_error{http::status::bad_request, "Invalid note",
                               "body must be at most 20000 characters"};
    }
}

} // namespace

net::awaitable<note_list> list_notes(db::pool& pool, const auth::user& actor,
                                     std::string_view sid) {
    const access_role role = co_await role_on_space(pool, actor, sid);
    if (role < access_role::viewer) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    auto owner = co_await pool.query(
        "SELECT u.username FROM spaces s JOIN users u ON u.id = s.owner_id WHERE s.id = $1::uuid",
        {std::string{sid}});
    const bool elevated = can_manage(role, actor);
    // Pinned cards float to the top; the rest sort by their latest touch.
    auto rows =
        co_await pool.query(std::string{"SELECT "} + kNoteColumns +
                                " FROM notes WHERE space_id = $1::uuid "
                                "ORDER BY (pinned_at IS NOT NULL) DESC, updated_at DESC LIMIT 500",
                            {std::string{sid}});
    note_list out;
    out.owner_username =
        owner.rows.empty() || !owner.rows[0].cells[0].has_value() ? "" : *owner.rows[0].cells[0];
    out.notes.reserve(rows.rows.size());
    const bool can_edit = role >= access_role::editor;
    for (const auto& row : rows.rows) {
        auto n = parse_note(row);
        n.can_delete = elevated || n.author == actor.username;
        n.can_edit = can_edit;
        n.can_pin = elevated;
        out.notes.push_back(std::move(n));
    }
    co_return out;
}

net::awaitable<note> create_note(db::pool& pool, const auth::user& actor, std::string_view sid,
                                 std::string_view title, std::string_view body) {
    if ((co_await role_on_space(pool, actor, sid)) < access_role::editor) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    const std::string title_text{title};
    const std::string body_text{body};
    validate_note(title_text, body_text);
    auto rows = co_await pool.query(
        "INSERT INTO notes (space_id, author, title, body) VALUES ($1::uuid, $2, $3, $4) "
        "RETURNING " +
            std::string{kNoteColumns},
        {std::string{sid}, actor.username, title_text, body_text});
    auto n = parse_note(rows.rows[0]);
    n.can_delete = true;
    n.can_edit = true;
    n.can_pin = can_manage(co_await role_on_space(pool, actor, sid), actor);
    co_return n;
}

net::awaitable<note> update_note(db::pool& pool, const auth::user& actor, std::string_view sid,
                                 std::string_view nid, std::string_view title,
                                 std::string_view body) {
    if ((co_await role_on_space(pool, actor, sid)) < access_role::editor) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    const std::string title_text{title};
    const std::string body_text{body};
    validate_note(title_text, body_text);
    // Any editor may edit any card — shared note spaces are collaborative —
    // but the last editor is recorded, so a foreign hand shows in their hue.
    auto rows = co_await pool.query(
        "UPDATE notes SET title = $3, body = $4, updated_at = now(), edited_by = $5 "
        "WHERE id = $1::uuid AND space_id = $2::uuid RETURNING " +
            std::string{kNoteColumns},
        {std::string{nid}, std::string{sid}, title_text, body_text, actor.username});
    if (rows.rows.empty()) {
        throw http::http_error{http::status::not_found, "Note not found"};
    }
    auto n = parse_note(rows.rows[0]);
    n.can_delete =
        can_manage(co_await role_on_space(pool, actor, sid), actor) || n.author == actor.username;
    n.can_edit = true;
    n.can_pin = can_manage(co_await role_on_space(pool, actor, sid), actor);
    co_return n;
}

net::awaitable<void> delete_note(db::pool& pool, const auth::user& actor, std::string_view sid,
                                 std::string_view nid) {
    const access_role role = co_await role_on_space(pool, actor, sid);
    if (role < access_role::viewer) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    // The author, the space owner, or an admin.
    auto rows = co_await pool.query("DELETE FROM notes WHERE id = $1::uuid AND space_id = $2::uuid "
                                    "AND ($3 OR author = $4 OR $5) RETURNING 1",
                                    {std::string{nid}, std::string{sid},
                                     role >= access_role::owner ? "true" : "false", actor.username,
                                     actor.role == "admin" ? "true" : "false"});
    if (rows.rows.empty()) {
        throw http::http_error{http::status::not_found, "Note not found"};
    }
    co_return;
}

net::awaitable<note> pin_note(db::pool& pool, const auth::user& actor, std::string_view sid,
                              std::string_view nid, bool pinned) {
    const access_role role = co_await role_on_space(pool, actor, sid);
    if (!can_manage(role, actor)) {
        throw http::http_error{http::status::forbidden, "Forbidden",
                               "only the space's owner can pin notes"};
    }
    // Named locals, not inline temporaries: gcc 15.1 ICEs (gimple_add_tmp_var)
    // on this coroutine otherwise; gcc 16 and clang are fine either way.
    const std::string pin_sql = "UPDATE notes SET pinned_at = CASE WHEN $3 THEN now() END "
                                "WHERE id = $1::uuid AND space_id = $2::uuid RETURNING " +
                                std::string{kNoteColumns};
    const std::string pin_value = pinned ? "true" : "false";
    auto rows = co_await pool.query(pin_sql, {std::string{nid}, std::string{sid}, pin_value});
    if (rows.rows.empty()) {
        throw http::http_error{http::status::not_found, "Note not found"};
    }
    auto n = parse_note(rows.rows[0]);
    n.can_pin = true;
    n.can_delete = can_manage(role, actor) || n.author == actor.username;
    n.can_edit = n.author == actor.username;
    co_return n;
}

} // namespace ether::sync
