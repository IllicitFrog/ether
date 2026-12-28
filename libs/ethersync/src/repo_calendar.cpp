// Calendar domain: events, date polls and photo metadata.
#include "ether/sync/repo.hpp"
#include "repo_shared.hpp"

#include <ether/http/problem.hpp>

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <algorithm>
#include <map>
#include <set>

namespace ether::sync {

namespace auth = ether::auth;
namespace db = ether::db;
namespace http = ether::http;

namespace {

calendar_event parse_event(const db::row& row, bool can_delete) {
    calendar_event ev;
    ev.id = *row.cells[0];
    ev.title = *row.cells[1];
    ev.description = *row.cells[2];
    ev.starts_at = *row.cells[3];
    ev.ends_at =
        row.cells[4].has_value() ? std::optional<std::string>{*row.cells[4]} : std::nullopt;
    ev.all_day = row.cells.size() > 5 && row.cells[5].value_or("0") == "1";
    ev.author = *row.cells[6];
    ev.created_at = *row.cells[7];
    ev.can_delete = can_delete;
    return ev;
}

constexpr auto kEventSelect =
    "SELECT id::text, title, description, starts_at::text, ends_at::text, all_day::int::text, "
    "author, created_at::text FROM calendar_events ";

// Postgres rejects malformed timestamps/dates with 22-class sqlstates; map
// those to 400s so bad input does not surface as a 500.
http::http_error bad_date(const db::error& err) {
    if (err.sqlstate().rfind("22", 0) == 0) {
        return http::http_error{http::status::bad_request, "Invalid date",
                                "dates must be ISO-8601 (YYYY-MM-DD or with time)"};
    }
    throw err;
}

} // namespace

net::awaitable<std::vector<calendar_event>> list_events(db::pool& pool, const auth::user& actor,
                                                        std::string_view sid) {
    const access_role role = co_await role_on_space(pool, actor, sid);
    if (role < access_role::viewer) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    const bool can_delete_any = can_manage(role, actor);
    auto rows = co_await pool.query(std::string{kEventSelect} +
                                        "WHERE space_id = $1::uuid ORDER BY starts_at LIMIT 1000",
                                    {std::string{sid}});
    std::vector<calendar_event> out;
    for (const auto& row : rows.rows) {
        out.push_back(parse_event(row, can_delete_any));
    }
    co_return out;
}

net::awaitable<calendar_event>
create_event(db::pool& pool, const auth::user& actor, std::string_view sid, std::string_view title,
             std::string_view description, std::string_view starts_at,
             const std::optional<std::string>& ends_at, bool all_day) {
    if ((co_await role_on_space(pool, actor, sid)) < access_role::editor) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    if (title.empty() || title.size() > 200) {
        throw http::http_error{http::status::bad_request, "Invalid event",
                               "title must be 1..200 characters"};
    }
    if (description.size() > 8 * 1024) {
        throw http::http_error{http::status::bad_request, "Invalid event",
                               "description must be at most 8192 characters"};
    }
    if (starts_at.empty()) {
        throw http::http_error{http::status::bad_request, "Invalid event", "starts_at is required"};
    }
    if (ends_at.has_value()) {
        // The cast validates the format (22-class errors become 400s through
        // bad_date); the comparison refuses a range that runs backwards.
        db::result ordered;
        try {
            ordered = co_await pool.query("SELECT ($1::timestamptz >= $2::timestamptz)::int::text",
                                          {std::string{*ends_at}, std::string{starts_at}});
        } catch (const db::error& err) {
            throw bad_date(err);
        }
        if (ordered.rows.empty() || *ordered.rows[0].cells[0] == "0") {
            throw http::http_error{http::status::bad_request, "Invalid event",
                                   "ends_at must not be before starts_at"};
        }
    }
    const std::string title_text{title};
    const std::string description_text{description};
    const std::string starts_text{starts_at};
    const std::string sid_text{sid};
    db::result rows;
    try {
        rows = co_await pool.query(
            "INSERT INTO calendar_events (space_id, title, description, starts_at, ends_at, "
            "all_day, author) VALUES ($1::uuid, $2, $3, $4::timestamptz, $5::timestamptz, "
            "$6, $7) RETURNING id::text, title, description, starts_at::text, ends_at::text, "
            "all_day::int::text, author, created_at::text",
            {sid_text, title_text, description_text, starts_text, ends_at,
             all_day ? "true" : "false", actor.username});
    } catch (const db::error& err) {
        throw bad_date(err);
    }
    co_return parse_event(rows.rows[0], true);
}

net::awaitable<void> delete_event(db::pool& pool, const auth::user& actor, std::string_view sid,
                                  std::string_view eid) {
    const access_role role = co_await role_on_space(pool, actor, sid);
    if (role < access_role::viewer) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    auto rows = co_await pool.query(
        "DELETE FROM calendar_events WHERE id = $1::uuid AND space_id = $2::uuid "
        "AND ($3 OR author = $4 OR $5) RETURNING 1",
        {std::string{eid}, std::string{sid}, role >= access_role::owner ? "true" : "false",
         actor.username, actor.role == "admin" ? "true" : "false"});
    if (rows.rows.empty()) {
        throw http::http_error{http::status::not_found, "Event not found"};
    }
    co_return;
}

net::awaitable<std::vector<calendar_poll>> list_polls(db::pool& pool, const auth::user& actor,
                                                      std::string_view sid) {
    const access_role role = co_await role_on_space(pool, actor, sid);
    if (role < access_role::viewer) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    const bool can_delete_any = can_manage(role, actor);
    auto polls = co_await pool.query(
        "SELECT id::text, question, author, created_at::text, closed::int::text "
        "FROM calendar_polls WHERE space_id = $1::uuid ORDER BY created_at DESC LIMIT 200",
        {std::string{sid}});
    auto opts = co_await pool.query("SELECT o.poll_id::text, o.id::text, o.date::text, v.voter "
                                    "FROM calendar_poll_options o "
                                    "LEFT JOIN calendar_poll_votes v ON v.option_id = o.id "
                                    "JOIN calendar_polls p ON p.id = o.poll_id "
                                    "WHERE p.space_id = $1::uuid ORDER BY o.date, v.voter",
                                    {std::string{sid}});
    std::map<std::string, calendar_poll> by_id;
    for (const auto& row : polls.rows) {
        calendar_poll poll;
        poll.id = *row.cells[0];
        poll.question = *row.cells[1];
        poll.author = *row.cells[2];
        poll.created_at = *row.cells[3];
        poll.closed = *row.cells[4] == "1";
        poll.can_delete = can_delete_any || poll.author == actor.username;
        by_id[poll.id] = std::move(poll);
    }
    for (const auto& row : opts.rows) {
        const auto poll_it = by_id.find(*row.cells[0]);
        if (poll_it == by_id.end()) {
            continue;
        }
        const std::string option_id = *row.cells[1];
        auto& options = poll_it->second.options;
        auto option_it =
            std::find_if(options.begin(), options.end(),
                         [&](const calendar_poll_option& o) { return o.id == option_id; });
        if (option_it == options.end()) {
            calendar_poll_option option;
            option.id = option_id;
            option.date = *row.cells[2];
            if (row.cells[3].has_value()) {
                option.voters.push_back(*row.cells[3]);
            }
            options.push_back(std::move(option));
        } else if (row.cells[3].has_value()) {
            option_it->voters.push_back(*row.cells[3]);
        }
    }
    std::vector<calendar_poll> out;
    out.reserve(by_id.size());
    for (auto& [_, poll] : by_id) {
        out.push_back(std::move(poll));
    }
    co_return out;
}

net::awaitable<calendar_poll> create_poll(db::pool& pool, const auth::user& actor,
                                          std::string_view sid, std::string_view question,
                                          const std::vector<std::string>& dates) {
    if ((co_await role_on_space(pool, actor, sid)) < access_role::editor) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    if (question.empty() || question.size() > 200) {
        throw http::http_error{http::status::bad_request, "Invalid poll",
                               "question must be 1..200 characters"};
    }
    if (dates.empty() || dates.size() > 60) {
        throw http::http_error{http::status::bad_request, "Invalid poll",
                               "provide 1..60 date options"};
    }
    calendar_poll poll;
    co_await pool.with_transaction([&](db::session& tx) -> net::awaitable<void> {
        db::result created;
        try {
            created = co_await tx.query(
                "INSERT INTO calendar_polls (space_id, question, author) "
                "VALUES ($1::uuid, $2, $3) "
                "RETURNING id::text, question, author, created_at::text, closed::int::text",
                {std::string{sid}, std::string{question}, actor.username});
        } catch (const db::error& err) {
            throw bad_date(err);
        }
        const auto& r = created.rows[0].cells;
        poll.id = *r[0];
        poll.question = *r[1];
        poll.author = *r[2];
        poll.created_at = *r[3];
        poll.closed = false;
        poll.can_delete = true;
        try {
            for (const auto& date : dates) {
                auto opt =
                    co_await tx.query("INSERT INTO calendar_poll_options (poll_id, date) "
                                      "VALUES ($1::uuid, $2::date) RETURNING id::text, date::text",
                                      {poll.id, date});
                poll.options.push_back(calendar_poll_option{
                    .id = *opt.rows[0].cells[0], .date = *opt.rows[0].cells[1], .voters = {}});
            }
        } catch (const db::error& err) {
            throw bad_date(err);
        }
        co_return;
    });
    co_return poll;
}

net::awaitable<void> delete_poll(db::pool& pool, const auth::user& actor, std::string_view sid,
                                 std::string_view pid) {
    const access_role role = co_await role_on_space(pool, actor, sid);
    if (role < access_role::viewer) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    auto rows = co_await pool.query(
        "DELETE FROM calendar_polls WHERE id = $1::uuid AND space_id = $2::uuid "
        "AND ($3 OR author = $4 OR $5) RETURNING 1",
        {std::string{pid}, std::string{sid}, role >= access_role::owner ? "true" : "false",
         actor.username, actor.role == "admin" ? "true" : "false"});
    if (rows.rows.empty()) {
        throw http::http_error{http::status::not_found, "Poll not found"};
    }
    co_return;
}

net::awaitable<void> set_poll_votes(db::pool& pool, const auth::user& actor, std::string_view sid,
                                    std::string_view pid,
                                    const std::vector<std::string>& option_ids) {
    if ((co_await role_on_space(pool, actor, sid)) < access_role::viewer) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    if (option_ids.size() > 60) {
        throw http::http_error{http::status::bad_request, "Invalid vote",
                               "at most 60 options can be selected"};
    }
    co_await pool.with_transaction([&](db::session& tx) -> net::awaitable<void> {
        auto poll = co_await tx.query("SELECT closed::int::text FROM calendar_polls WHERE id = "
                                      "$1::uuid AND space_id = $2::uuid",
                                      {std::string{pid}, std::string{sid}});
        if (poll.rows.empty()) {
            throw http::http_error{http::status::not_found, "Poll not found"};
        }
        if (*poll.rows[0].cells[0] == "1") {
            throw http::http_error{http::status::conflict, "Poll closed",
                                   "this poll no longer accepts votes"};
        }
        // Voting replaces the caller's previous selection wholesale.
        co_await tx.query("DELETE FROM calendar_poll_votes v USING calendar_poll_options o "
                          "WHERE v.option_id = o.id AND o.poll_id = $1::uuid AND v.voter = $2",
                          {std::string{pid}, actor.username});
        std::set<std::string> unique(option_ids.begin(), option_ids.end());
        for (const auto& option : unique) {
            co_await tx.query("INSERT INTO calendar_poll_votes (option_id, voter) "
                              "SELECT id, $2 FROM calendar_poll_options WHERE id = $1::uuid AND "
                              "poll_id = $3::uuid "
                              "ON CONFLICT DO NOTHING",
                              {option, actor.username, std::string{pid}});
        }
        co_return;
    });
    co_return;
}

net::awaitable<void> set_poll_closed(db::pool& pool, const auth::user& actor, std::string_view sid,
                                     std::string_view pid, bool closed) {
    const access_role role = co_await role_on_space(pool, actor, sid);
    if (role < access_role::viewer) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    auto rows = co_await pool.query(
        "UPDATE calendar_polls SET closed = $3 WHERE id = $1::uuid AND space_id = $2::uuid "
        "AND ($4 OR author = $5 OR $6) RETURNING 1",
        {std::string{pid}, std::string{sid}, closed ? "true" : "false",
         role >= access_role::owner ? "true" : "false", actor.username,
         actor.role == "admin" ? "true" : "false"});
    if (rows.rows.empty()) {
        throw http::http_error{http::status::not_found, "Poll not found"};
    }
    co_return;
}

net::awaitable<std::optional<stored_photo_meta>> read_photo_meta(db::pool& pool,
                                                                 std::string_view nid) {
    auto rows = co_await pool.query(
        "SELECT taken_at, lat::text, lon::text, make, model, width::text, height::text "
        "FROM photo_meta WHERE node_id = $1::uuid",
        {std::string{nid}});
    if (rows.rows.empty()) {
        co_return std::nullopt;
    }
    const auto& c = rows.rows[0].cells;
    stored_photo_meta meta;
    meta.taken_at = c[0].value_or("");
    if (c[1].has_value()) {
        meta.lat = std::stod(*c[1]);
    }
    if (c[2].has_value()) {
        meta.lon = std::stod(*c[2]);
    }
    meta.make = c[3].value_or("");
    meta.model = c[4].value_or("");
    meta.width = std::stoi(c[5].value_or("0"));
    meta.height = std::stoi(c[6].value_or("0"));
    co_return meta;
}

// Splits the comma-joined tag list back out; the tag charset has no commas.
std::vector<std::string> split_csv_tags(const std::string& joined) {
    std::vector<std::string> out;
    std::size_t start = 0;
    while (start <= joined.size()) {
        const std::size_t comma = joined.find(',', start);
        if (comma == std::string::npos) {
            if (const auto part = joined.substr(start); !part.empty()) {
                out.push_back(part);
            }
            break;
        }
        if (const auto part = joined.substr(start, comma - start); !part.empty()) {
            out.push_back(part);
        }
        start = comma + 1;
    }
    return out;
}

net::awaitable<std::map<std::string, stored_photo_meta>>
read_photo_meta_batch(db::pool& pool, std::string_view sid, const std::vector<node_info>& nodes) {
    std::map<std::string, stored_photo_meta> out;
    if (nodes.empty()) {
        co_return out;
    }
    std::string ids = "{";
    for (const auto& node : nodes) {
        if (ids.size() > 1) {
            ids += ',';
        }
        ids += node.id;
    }
    ids += '}';
    const std::vector<std::optional<std::string>> params{std::string{sid}, ids};
    // tags flatten comma-joined: the charset excludes commas, like recipes.
    auto rows = co_await pool.query(
        "SELECT node_id::text, taken_at, lat::text, lon::text, make, model, width::text, "
        "height::text, array_to_string(tags, ',') FROM photo_meta "
        "WHERE space_id = $1::uuid AND node_id = ANY($2::uuid[])",
        params);
    for (const auto& row : rows.rows) {
        const auto& c = row.cells;
        stored_photo_meta meta;
        meta.taken_at = c[1].value_or("");
        if (c[2].has_value()) {
            meta.lat = std::stod(*c[2]);
        }
        if (c[3].has_value()) {
            meta.lon = std::stod(*c[3]);
        }
        meta.make = c[4].value_or("");
        meta.model = c[5].value_or("");
        meta.width = std::stoi(c[6].value_or("0"));
        meta.height = std::stoi(c[7].value_or("0"));
        for (const auto& tag : split_csv_tags(c[8].value_or(""))) {
            meta.tags.push_back(tag);
        }
        out.emplace(c[0].value_or(""), std::move(meta));
    }
    co_return out;
}

// Gallery tags share the recipe charset and canonical spelling (lowercase,
// single inner spaces, no edge spaces or hyphens, de-duplicated) so both tag
// systems behave the same. Invalid tags are rejected, not stripped.
std::vector<std::string> canonical_photo_tags(const std::vector<std::string>& tags) {
    std::vector<std::string> out;
    for (const auto& tag : tags) {
        std::string cleaned;
        bool last_space = true; // eats leading spaces too
        for (const char c : tag) {
            const char lower = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (lower == ' ') {
                if (!last_space) {
                    cleaned.push_back(' ');
                    last_space = true;
                }
            } else {
                cleaned.push_back(lower);
                last_space = false;
            }
        }
        while (!cleaned.empty() && (cleaned.back() == ' ' || cleaned.back() == '-')) {
            cleaned.pop_back();
        }
        cleaned.erase(0, cleaned.find_first_not_of('-'));
        if (!cleaned.empty() && std::find(out.begin(), out.end(), cleaned) == out.end()) {
            out.push_back(std::move(cleaned));
        }
    }
    return out;
}

// Replaces the photo's whole tag list; the meta row is created bare when the
// photo never produced EXIF data. Editor role on the node.
net::awaitable<std::vector<std::string>> set_photo_tags(db::pool& pool, const auth::user& actor,
                                                        std::string_view nid,
                                                        std::vector<std::string> tags) {
    const node_info node = co_await get_node(pool, actor, nid);
    if (node.is_dir) {
        throw http::http_error{http::status::bad_request, "Not a photo"};
    }
    if ((co_await role_on_node(pool, actor, node)) < access_role::editor) {
        throw http::http_error{http::status::forbidden, "Forbidden", "editor access required"};
    }
    if (tags.size() > 20) {
        throw http::http_error{http::status::bad_request, "Too many tags",
                               "at most 20 tags per photo"};
    }
    const auto canonical = canonical_photo_tags(tags);
    for (const auto& tag : canonical) {
        if (tag.empty() || tag.size() > 30 ||
            tag.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789 -") != std::string::npos) {
            throw http::http_error{
                http::status::bad_request, "Invalid tag",
                "tags are 1..30 characters of lowercase letters, digits, spaces and hyphens"};
        }
    }
    std::string literal = "{";
    for (std::size_t i = 0; i < canonical.size(); i++) {
        if (i > 0) {
            literal += ',';
        }
        literal += canonical[i];
    }
    literal += '}';
    // Extra params are positional: p, h
    co_await pool.query(
        "INSERT INTO photo_meta (node_id, space_id, tags) VALUES ($1::uuid, $2::uuid, $3::text[]) "
        "ON CONFLICT (node_id) DO UPDATE SET tags = EXCLUDED.tags, updated_at = now()",
        {std::string{nid}, std::string{node.space_id}, literal});
    co_return canonical;
}

// Rename merges onto an existing tag: arrays re-aggregate distinct.
net::awaitable<std::int64_t> rename_photo_tag(db::pool& pool, const auth::user& actor,
                                              std::string_view sid, std::string_view from,
                                              std::string_view to) {
    if ((co_await role_on_space(pool, actor, sid)) < access_role::editor) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    const auto target = canonical_photo_tags({std::string{to}});
    if (target.empty() || target.front().size() > 30 ||
        target.front().find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789 -") !=
            std::string::npos) {
        throw http::http_error{
            http::status::bad_request, "Invalid tag",
            "tags are 1..30 characters of lowercase letters, digits, spaces and hyphens"};
    }
    auto rows =
        co_await pool.query("UPDATE photo_meta p SET tags = (SELECT array_agg(DISTINCT t) FROM "
                            "(SELECT unnest(array_remove(p.tags, $2)) AS t UNION ALL "
                            "SELECT $3 WHERE $2 = ANY(p.tags)) s), updated_at = now() "
                            "WHERE p.space_id = $1::uuid AND $2 = ANY(p.tags) RETURNING 1",
                            {std::string{sid}, std::string{from}, target.front()});
    co_return static_cast<std::int64_t>(rows.rows.size());
}

net::awaitable<std::int64_t> delete_photo_tag(db::pool& pool, const auth::user& actor,
                                              std::string_view sid, std::string_view tag) {
    if ((co_await role_on_space(pool, actor, sid)) < access_role::editor) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    auto rows = co_await pool.query(
        "UPDATE photo_meta SET tags = COALESCE(array_remove(tags, $2), '{}'::text[]), "
        "updated_at = now() WHERE space_id = $1::uuid AND $2 = ANY(tags) RETURNING 1",
        {std::string{sid}, std::string{tag}});
    co_return static_cast<std::int64_t>(rows.rows.size());
}

// Distinct tags with per-tag photo counts for the filter chips.
net::awaitable<std::vector<photo_tag_count>>
list_photo_tags(db::pool& pool, const auth::user& actor, std::string_view sid) {
    if ((co_await role_on_space(pool, actor, sid)) < access_role::viewer) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    const auto rows = co_await pool.query(
        "SELECT tag, count(*)::bigint::text FROM photo_meta, unnest(tags) AS tag "
        "WHERE space_id = $1::uuid GROUP BY tag ORDER BY tag",
        {std::string{sid}});
    std::vector<photo_tag_count> out;
    for (const auto& row : rows.rows) {
        out.push_back(
            photo_tag_count{.tag = *row.cells[0], .count = std::stoll(row.cells[1].value_or("0"))});
    }
    co_return out;
}

net::awaitable<void> upsert_photo_meta(db::pool& pool, std::string_view nid, std::string_view sid,
                                       const image::photo_meta meta) {
    // Nullable numerics go through one guarded conversion: dereferencing a
    // disengaged optional inside a ternary trips gcc's hardening asserts.
    const auto opt_num = [](const std::optional<double>& v) -> std::optional<std::string> {
        if (!v.has_value()) {
            return std::nullopt;
        }
        return std::to_string(*v);
    };
    co_await pool.query(
        "INSERT INTO photo_meta (node_id, space_id, taken_at, lat, lon, make, model, width, "
        "height) VALUES ($1::uuid, $2::uuid, $3, $4, $5, $6, $7, $8, $9) "
        "ON CONFLICT (node_id) DO UPDATE SET taken_at = EXCLUDED.taken_at, lat = EXCLUDED.lat, "
        "lon = EXCLUDED.lon, make = EXCLUDED.make, model = EXCLUDED.model, "
        "width = EXCLUDED.width, height = EXCLUDED.height, updated_at = now()",
        {std::string{nid}, std::string{sid}, meta.taken_at, opt_num(meta.lat), opt_num(meta.lon),
         meta.make, meta.model, std::to_string(meta.width), std::to_string(meta.height)});
    co_return;
}

net::awaitable<void> update_photo_meta_dims(db::pool& pool, std::string_view nid,
                                            std::string_view sid, int width, int height) {
    // No row is fine: photos that never had EXIF get nothing to preserve.
    co_await pool.query(
        "UPDATE photo_meta SET width = $3::int, height = $4::int, updated_at = now() "
        "WHERE node_id = $1::uuid AND space_id = $2::uuid",
        {std::string{nid}, std::string{sid}, std::to_string(width), std::to_string(height)});
    co_return;
}

} // namespace ether::sync
