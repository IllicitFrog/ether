// Notes space domain: flat note cards whose bodies are LINES, each carrying
// its author — a shared shopping list where every line keeps whoever wrote
// it. Bodies store a JSON array of {t, a}; edits arrive as plain text and the
// server diffs them against the stored lines so kept lines keep their author
// and new lines land on the editor. The space's discussion area rides
// board_posts and its routes, so this file covers the cards alone.
#include "ether/sync/repo.hpp"
#include "repo_shared.hpp"

#include <ether/http/problem.hpp>

#include <boost/json.hpp>

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ether::sync {

namespace auth = ether::auth;
namespace db = ether::db;
namespace http = ether::http;
namespace json = boost::json;

namespace {

constexpr std::size_t kMaxLines = 200;
constexpr std::size_t kMaxLineLength = 1000;

constexpr const char* kNoteColumns =
    "id::text, author, title, body, created_at::text, updated_at::text, "
    "(pinned_at IS NOT NULL)::int::text, COALESCE(edited_by, '')";

note_line parse_line(const json::value& v) {
    const auto& obj = v.as_object();
    return note_line{.text = std::string{obj.at("t").as_string()},
                     .author = std::string{obj.at("a").as_string()}};
}

// Decodes the stored JSON body; a body that fails to parse (pre-migration
// rows can no longer exist, but stay defensive) becomes one empty line.
std::vector<note_line> parse_lines(const std::string& body_json) {
    std::vector<note_line> out;
    try {
        const auto arr = json::parse(body_json).as_array();
        out.reserve(arr.size());
        for (const auto& v : arr) {
            out.push_back(parse_line(v));
        }
    } catch (const std::exception&) {
        out.clear();
    }
    return out;
}

std::string store_lines(const std::vector<note_line>& lines) {
    json::array arr;
    for (const auto& line : lines) {
        arr.push_back(json::object{{"t", line.text}, {"a", line.author}});
    }
    return json::serialize(arr);
}

// Plain-text body -> lines: kept lines inherit their author by exact text
// match (greedy, order-preserving); new or rewritten lines belong to the
// editor. Validation lives with the split so every write path shares it.
std::vector<note_line> body_to_lines(std::string_view body, const std::string& fallback,
                                     const std::vector<note_line>& previous) {
    std::vector<std::string> texts;
    std::string current;
    for (const char ch : body) {
        if (ch == '\n') {
            texts.push_back(current);
            current.clear();
        } else {
            current.push_back(ch);
        }
    }
    texts.push_back(current);
    while (!texts.empty() && texts.back().empty() && texts.size() > 1) {
        texts.pop_back(); // trailing newline is not an extra line
    }
    if (texts.size() == 1 && texts[0].empty()) {
        texts.clear(); // an empty body is zero lines
    }
    if (texts.size() > kMaxLines) {
        throw http::http_error{http::status::bad_request, "Invalid note",
                               "a note holds at most 200 lines"};
    }
    std::vector<note_line> out;
    out.reserve(texts.size());
    std::vector<bool> used(previous.size(), false);
    for (const auto& text : texts) {
        if (text.size() > kMaxLineLength) {
            throw http::http_error{http::status::bad_request, "Invalid note",
                                   "lines must be at most 1000 characters"};
        }
        std::optional<std::size_t> match;
        for (std::size_t i = 0; i < previous.size(); ++i) {
            if (!used[i] && previous[i].text == text) {
                match = i;
                break;
            }
        }
        if (match.has_value()) {
            used[*match] = true;
            out.push_back(note_line{.text = text, .author = previous[*match].author});
        } else {
            out.push_back(note_line{.text = text, .author = fallback});
        }
    }
    return out;
}

note parse_note(const db::row& row) {
    const auto& c = row.cells;
    return note{.id = *c[0],
                .author = *c[1],
                .title = *c[2],
                .lines = parse_lines(*c[3]),
                .created_at = *c[4],
                .updated_at = *c[5],
                .edited_by = c[7]->empty() ? std::nullopt : std::optional<std::string>{*c[7]},
                .pinned = *c[6] == "1",
                .can_delete = false,
                .can_edit = false,
                .can_pin = false};
}

void validate_title(const std::string& title) {
    if (title.empty() || title.size() > 200) {
        throw http::http_error{http::status::bad_request, "Invalid note",
                               "title must be 1..200 characters"};
    }
}

} // namespace

net::awaitable<std::vector<note>> list_notes(db::pool& pool, const auth::user& actor,
                                             std::string_view sid) {
    const access_role role = co_await role_on_space(pool, actor, sid);
    if (role < access_role::viewer) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    const bool can_edit = role >= access_role::editor;
    // Pinned cards float to the top; the rest sort by their latest touch.
    auto rows =
        co_await pool.query(std::string{"SELECT "} + kNoteColumns +
                                " FROM notes WHERE space_id = $1::uuid "
                                "ORDER BY (pinned_at IS NOT NULL) DESC, updated_at DESC LIMIT 500",
                            {std::string{sid}});
    std::vector<note> out;
    out.reserve(rows.rows.size());
    for (const auto& row : rows.rows) {
        auto n = parse_note(row);
        n.can_delete = can_edit;
        n.can_edit = can_edit;
        n.can_pin = can_edit;
        out.push_back(std::move(n));
    }
    co_return out;
}

net::awaitable<note> create_note(db::pool& pool, const auth::user& actor, std::string_view sid,
                                 std::string_view title, std::string_view body) {
    if ((co_await role_on_space(pool, actor, sid)) < access_role::editor) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    const std::string title_text{title};
    validate_title(title_text);
    const std::string body_text{body};
    const std::vector<note_line> lines = body_to_lines(body_text, actor.username, {});
    auto rows = co_await pool.query(
        "INSERT INTO notes (space_id, author, title, body) VALUES ($1::uuid, $2, $3, $4::jsonb) "
        "RETURNING " +
            std::string{kNoteColumns},
        {std::string{sid}, actor.username, title_text, store_lines(lines)});
    auto n = parse_note(rows.rows[0]);
    n.can_delete = true;
    n.can_edit = true;
    n.can_pin = true; // creation just proved editor rights
    co_return n;
}

net::awaitable<note> update_note(db::pool& pool, const auth::user& actor, std::string_view sid,
                                 std::string_view nid, std::string_view title,
                                 std::string_view body) {
    if ((co_await role_on_space(pool, actor, sid)) < access_role::editor) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    const std::string title_text{title};
    validate_title(title_text);
    // Load the stored lines first: the plain-text edit diffs against them, so
    // kept lines keep their author and new lines land on this editor.
    auto existing =
        co_await pool.query("SELECT body FROM notes WHERE id = $1::uuid AND space_id = $2::uuid",
                            {std::string{nid}, std::string{sid}});
    if (existing.rows.empty()) {
        throw http::http_error{http::status::not_found, "Note not found"};
    }
    const auto previous = parse_lines(*existing.rows[0].cells[0]);
    const std::string body_text{body};
    const std::vector<note_line> lines = body_to_lines(body_text, actor.username, previous);
    auto rows = co_await pool.query(
        "UPDATE notes SET title = $3, body = $4::jsonb, updated_at = now(), edited_by = $5 "
        "WHERE id = $1::uuid AND space_id = $2::uuid RETURNING " +
            std::string{kNoteColumns},
        {std::string{nid}, std::string{sid}, title_text, store_lines(lines), actor.username});
    // Racing delete between the existence check and the UPDATE would return
    // no rows — indexing rows[0] then would be UB.
    if (rows.rows.empty()) {
        throw http::http_error{http::status::not_found, "Note not found"};
    }
    auto n = parse_note(rows.rows[0]);
    n.can_delete = true; // the updater just proved editor rights
    n.can_edit = true;
    n.can_pin = true;
    co_return n;
}

net::awaitable<void> delete_note(db::pool& pool, const auth::user& actor, std::string_view sid,
                                 std::string_view nid) {
    // Editors maintain the space together: any editor may delete any card.
    const access_role role = co_await role_on_space(pool, actor, sid);
    if (role < access_role::editor) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    auto rows = co_await pool.query(
        "DELETE FROM notes WHERE id = $1::uuid AND space_id = $2::uuid RETURNING 1",
        {std::string{nid}, std::string{sid}});
    if (rows.rows.empty()) {
        throw http::http_error{http::status::not_found, "Note not found"};
    }
    co_return;
}

net::awaitable<note> pin_note(db::pool& pool, const auth::user& actor, std::string_view sid,
                              std::string_view nid, bool pinned) {
    // Editors organize the space together: any editor may pin.
    const access_role role = co_await role_on_space(pool, actor, sid);
    if (role < access_role::editor) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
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
    n.can_delete = true; // the pin just proved editor rights
    n.can_edit = true;
    co_return n;
}

} // namespace ether::sync
