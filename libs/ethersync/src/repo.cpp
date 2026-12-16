#include "ether/sync/repo.hpp"

#include <ether/sync/federation.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <format>
#include <limits>
#include <map>
#include <set>
#include <span>
#include <stdexcept>

#include <argon2.h>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/json.hpp>
#include <ether/auth/password.hpp>
#include <ether/http/problem.hpp>

namespace ether::sync {

namespace http = ether::http;
namespace auth = ether::auth;
namespace db = ether::db;
namespace store = ether::store;
namespace json = boost::json;

namespace {

template <typename... Args> std::vector<std::optional<std::string>> params_of(Args... args) {
    std::vector<std::optional<std::string>> out;
    out.reserve(sizeof...(args));
    (out.emplace_back(std::move(args)), ...);
    return out;
}

// Notification gating. 'message' follows the user's chat_notify flag; 'board'
// activity is per-space opt-in (space_notify row) since spaces are silent by
// default. 'space' share invitations always arrive — they are how a user
// learns a space was shared with them at all — and 'transfer' is a one-time
// actionable event.
constexpr const char* kNotifyGate = R"(
    ($2 <> 'message' OR EXISTS (SELECT 1 FROM users WHERE id = $1::uuid AND chat_notify))
    AND ($2 <> 'board' OR EXISTS (SELECT 1 FROM space_notify
         WHERE user_id = $1::uuid AND space_id::text = $6)))";

constexpr const char* kNotifyGateUsers = R"(
    ($2 <> 'message' OR EXISTS (SELECT 1 FROM users WHERE id = u::uuid AND chat_notify))
    AND ($2 <> 'board' OR EXISTS (SELECT 1 FROM space_notify n
         WHERE n.user_id = u::uuid AND n.space_id::text = $6)))";

net::awaitable<void> notify_user(db::pool& pool, std::string_view user_id, std::string_view kind,
                                 std::string_view title, std::string_view body,
                                 std::string_view link, std::string_view subject_id = "") {
    co_await pool.query("INSERT INTO notifications (user_id, kind, title, body, link, subject_id) "
                        "SELECT $1::uuid, $2, $3, $4, $5, $6 WHERE " +
                            std::string{kNotifyGate},
                        params_of(std::string{user_id}, std::string{kind}, std::string{title},
                                  std::string{body}, std::string{link}, std::string{subject_id}));
    co_return;
}

// Batched fan-out: one INSERT for all recipients instead of a round trip
// each. Ids are uuid strings, so the array literal needs no escaping.
net::awaitable<void> notify_users(db::pool& pool, const std::vector<std::string>& user_ids,
                                  std::string_view kind, std::string_view title,
                                  std::string_view body, std::string_view link,
                                  std::string_view subject_id = "") {
    if (user_ids.empty()) {
        co_return;
    }
    std::string ids;
    for (const auto& id : user_ids) {
        if (!ids.empty()) {
            ids += ',';
        }
        ids += id;
    }
    co_await pool.query("INSERT INTO notifications (user_id, kind, title, body, link, subject_id) "
                        "SELECT u::uuid, $2, $3, $4, $5, $6 FROM unnest($1::uuid[]) AS u WHERE " +
                            std::string{kNotifyGateUsers},
                        params_of("{" + ids + "}", std::string{kind}, std::string{title},
                                  std::string{body}, std::string{link}, std::string{subject_id}));
    co_return;
}

void validate_name(std::string_view name) {
    // Control characters (a NUL in particular) would be truncated at the
    // libpq C-string boundary and stored under a different name than the
    // client sent — reject rather than silently rewrite.
    const bool control = std::any_of(name.begin(), name.end(), [](char c) {
        return static_cast<unsigned char>(c) < 0x20 || c == '\x7f';
    });
    if (name.empty() || name.size() > 255 || control || name.find('/') != std::string_view::npos ||
        name == "." || name == "..") {
        throw http::http_error{http::status::bad_request, "Invalid name",
                               "1..255 printable characters, no '/', not '.' or '..'"};
    }
}

// Path parameters are spliced into $n::uuid casts; a non-uuid reaches
// Postgres as a cast error and surfaces as a 500. Validate once, cheaply.
void require_uuid(std::string_view id) {
    const bool shaped = id.size() == 36 && id[8] == '-' && id[13] == '-' && id[18] == '-' &&
                        id[23] == '-' && std::all_of(id.begin(), id.end(), [](char c) {
                            return c == '-' || (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                                   (c >= 'A' && c <= 'F');
                        });
    if (!shaped) {
        throw http::http_error{http::status::bad_request, "Invalid id",
                               "expected a uuid-shaped identifier"};
    }
}

// Appends one journal row + transactional NOTIFY on the same session.
net::awaitable<void> journal_append(db::session& tx, const std::string& space_id,
                                    const std::string& node_id, std::string_view kind,
                                    const std::string& name,
                                    const std::optional<std::string>& parent_id,
                                    const std::optional<std::string>& version_id, bool is_dir,
                                    std::int64_t size, const std::string& actor_id) {
    const auto res = co_await tx.query(
        "INSERT INTO journal (space_id, seq, node_id, kind, name, parent_id, version_id, is_dir, "
        "size, actor_id) VALUES ($1, (SELECT COALESCE(MAX(seq), 0) + 1 FROM journal WHERE "
        "space_id = $1), $2, $3, $4, $5, $6, $7, $8, $9) RETURNING seq",
        {space_id, node_id, std::string{kind}, name, parent_id, version_id, is_dir ? "t" : "f",
         std::to_string(size), actor_id});
    if (res.rows.size() != 1) {
        throw std::runtime_error{"journal append failed"};
    }
    co_await tx.query("SELECT pg_notify('ether_journal', $1)",
                      {space_id + ":" + *res.rows[0].cells[0]});
}

space_info parse_space(const db::row& row) {
    space_info info;
    info.id = *row.cells[0];
    info.name = *row.cells[1];
    info.retention_versions = std::stoll(*row.cells[2]);
    info.seq = row.cells[3]->empty() ? 0 : std::stoll(*row.cells[3]);
    info.created_at = *row.cells[4];
    info.kind = row.cells.size() > 5 ? row.cells[5].value_or("files") : "files";
    info.notify = row.cells.size() > 6 && *row.cells[6] == "1";
    return info;
}

node_info parse_node(const db::row& row) {
    node_info info;
    info.id = *row.cells[0];
    info.space_id = *row.cells[1];
    info.parent_id = row.cells[2];
    info.name = *row.cells[3];
    info.is_dir = *row.cells[4] == "1";
    info.current_version_id = row.cells[5];
    info.size = std::stoll(*row.cells[6]);
    info.trashed = *row.cells[7] == "1";
    info.created_at = row.cells.size() > 8 ? row.cells[8].value_or("") : "";
    return info;
}

// Booleans are cast to int: PG18 renders bool::text as true/false, older
// versions as t/f — ::int is stable everywhere.
constexpr const char* kNodeSelect =
    "SELECT n.id::text, n.space_id::text, n.parent_id::text, n.name, n.is_dir::int, "
    "n.current_version_id::text, COALESCE((SELECT size FROM versions WHERE id = "
    "n.current_version_id), 0)::text, (n.deleted_at IS NOT NULL)::int, n.created_at::text "
    "FROM nodes n ";

net::awaitable<node_info> fetch_node(db::pool& pool, std::string_view nid) {
    require_uuid(nid);
    auto rows =
        co_await pool.query(std::string{kNodeSelect} + "WHERE n.id = $1::uuid", {std::string{nid}});
    if (rows.rows.empty()) {
        throw http::http_error{http::status::not_found, "Node not found"};
    }
    co_return parse_node(rows.rows[0]);
}

// True when any ancestor of the node is soft-deleted. Trashing a folder
// marks only the folder row; its children keep their flags clear, so
// node.trashed alone does not mean "hidden under the trash".
net::awaitable<bool> under_trashed_ancestor(db::pool& pool, const node_info& node) {
    if (!node.parent_id.has_value()) {
        co_return false;
    }
    auto rows = co_await pool.query(
        "WITH RECURSIVE up(id, parent_id) AS ("
        "  SELECT id, parent_id FROM nodes WHERE id = $1::uuid"
        "  UNION"
        "  SELECT n.id, n.parent_id FROM nodes n JOIN up c ON n.id = c.parent_id"
        ") SELECT 1 FROM up JOIN nodes d ON d.id = up.id WHERE d.deleted_at IS NOT NULL LIMIT 1",
        {*node.parent_id});
    co_return !rows.rows.empty();
}

std::string conflict_suffix() {
    const auto now = std::chrono::system_clock::now();
    const std::time_t time = std::chrono::system_clock::to_time_t(now);
    std::tm tm{};
    localtime_r(&time, &tm);
    return std::format(" (conflicted copy {:04}-{:02}-{:02})", tm.tm_year + 1900, tm.tm_mon + 1,
                       tm.tm_mday);
}

} // namespace

net::awaitable<space_info> create_space(db::pool& pool, const auth::user& actor,
                                        std::string_view name, std::string_view kind) {
    validate_name(name);
    if (!known_space_kind(kind)) {
        throw http::http_error{http::status::bad_request, "Unknown space kind",
                               "kind must be one of: files, gallery, board, calendar, recipe, "
                               "office"};
    }
    space_info created;
    co_await pool.with_transaction([&](db::session& tx) -> net::awaitable<void> {
        auto rows = co_await tx.query(
            "INSERT INTO spaces (owner_id, name, kind, position) "
            "VALUES ($1::uuid, $2, $3, "
            "(SELECT COALESCE(MAX(position) + 1, 0) FROM spaces WHERE owner_id = $1::uuid)) "
            "RETURNING id::text, name, retention_versions::text, '0'::text, created_at::text, kind",
            {actor.id, std::string{name}, std::string{kind}});
        created = parse_space(rows.rows[0]);
        co_return;
    });
    co_return created;
}

net::awaitable<std::vector<space_info>> list_spaces(db::pool& pool, const auth::user& actor) {
    auto rows = co_await pool.query(
        "SELECT s.id::text, s.name, s.retention_versions::text, "
        "(SELECT COALESCE(MAX(seq), 0) FROM journal WHERE space_id = s.id)::text, "
        "s.created_at::text, s.kind, "
        "EXISTS (SELECT 1 FROM space_notify n WHERE n.user_id = $1::uuid "
        "AND n.space_id = s.id)::int::text FROM spaces s "
        "WHERE s.owner_id = $1::uuid AND s.deleted_at IS NULL "
        "ORDER BY s.position, s.created_at",
        {actor.id});
    std::vector<space_info> out;
    for (const auto& row : rows.rows) {
        out.push_back(parse_space(row));
    }
    co_return out;
}

net::awaitable<void> reorder_spaces(db::pool& pool, const auth::user& actor,
                                    const std::vector<std::string>& ids) {
    // The list must name every live space of the caller exactly once: the new
    // order is written wholesale, so a partial list would orphan the rest.
    auto owned = co_await pool.query(
        "SELECT count(*) FROM spaces WHERE owner_id = $1::uuid AND deleted_at IS NULL", {actor.id});
    const std::int64_t live = std::stoll(*owned.rows[0].cells[0]);
    if (static_cast<std::int64_t>(ids.size()) != live || live == 0) {
        throw http::http_error{http::status::bad_request, "Invalid space order",
                               "the list must contain every one of your spaces exactly once"};
    }
    co_await pool.with_transaction([&](db::session& tx) -> net::awaitable<void> {
        std::set<std::string> seen;
        for (std::size_t i = 0; i < ids.size(); ++i) {
            if (!seen.insert(ids[i]).second) {
                throw http::http_error{http::status::bad_request, "Invalid space order",
                                       "duplicate space in the list"};
            }
            auto res = co_await tx.query(
                "UPDATE spaces SET position = $1 WHERE id = $2::uuid AND owner_id = $3::uuid "
                "AND deleted_at IS NULL",
                params_of(std::to_string(i), ids[i], actor.id));
            if (res.affected != 1) {
                throw http::http_error{
                    http::status::bad_request, "Invalid space order",
                    "the list must contain every one of your spaces exactly once"};
            }
        }
        co_return;
    });
    co_return;
}

// ---- soft-deleted spaces & instance settings ----------------------------------

net::awaitable<instance_settings> read_settings(db::pool& pool) {
    instance_settings out;
    auto rows = co_await pool.query(
        "SELECT key, value #>> '{}' FROM settings "
        "WHERE key IN ('space_grace_days', 'user_grace_days', 'trash_grace_days', "
        "'registration_mode')");
    for (const auto& row : rows.rows) {
        if (!row.cells[0].has_value() || !row.cells[1].has_value()) {
            continue;
        }
        const std::string& key = *row.cells[0];
        const std::string& val = *row.cells[1];
        if (key == "space_grace_days") {
            try {
                out.space_grace_days = std::stoi(val);
            } catch (const std::exception&) {
            }
        } else if (key == "user_grace_days") {
            try {
                out.user_grace_days = std::stoi(val);
            } catch (const std::exception&) {
            }
        } else if (key == "trash_grace_days") {
            try {
                out.trash_grace_days = std::stoi(val);
            } catch (const std::exception&) {
            }
        } else if (key == "registration_mode" && (val == "public" || val == "approval")) {
            out.registration_mode = val;
        }
    }
    out.space_grace_days = std::clamp(out.space_grace_days, 0, 3650);
    out.user_grace_days = std::clamp(out.user_grace_days, 0, 3650);
    out.trash_grace_days = std::clamp(out.trash_grace_days, 0, 3650);
    co_return out;
}

net::awaitable<void> write_space_grace_days(db::pool& pool, int days) {
    days = std::clamp(days, 0, 3650);
    co_await pool.query("INSERT INTO settings (key, value) VALUES ('space_grace_days', $1::jsonb) "
                        "ON CONFLICT (key) DO UPDATE SET value = EXCLUDED.value",
                        {std::to_string(days)});
    co_return;
}

net::awaitable<void> write_user_grace_days(db::pool& pool, int days) {
    days = std::clamp(days, 0, 3650);
    co_await pool.query("INSERT INTO settings (key, value) VALUES ('user_grace_days', $1::jsonb) "
                        "ON CONFLICT (key) DO UPDATE SET value = EXCLUDED.value",
                        {std::to_string(days)});
    co_return;
}

net::awaitable<void> write_trash_grace_days(db::pool& pool, int days) {
    days = std::clamp(days, 0, 3650);
    co_await pool.query("INSERT INTO settings (key, value) VALUES ('trash_grace_days', $1::jsonb) "
                        "ON CONFLICT (key) DO UPDATE SET value = EXCLUDED.value",
                        {std::to_string(days)});
    co_return;
}

net::awaitable<void> write_registration_mode(db::pool& pool, std::string_view mode) {
    const std::string normalized = mode == "approval" ? "\"approval\"" : "\"public\"";
    co_await pool.query("INSERT INTO settings (key, value) VALUES ('registration_mode', $1::jsonb) "
                        "ON CONFLICT (key) DO UPDATE SET value = EXCLUDED.value",
                        {normalized});
    co_return;
}

net::awaitable<void> soft_delete_space(db::pool& pool, const auth::user& actor,
                                       std::string_view sid) {
    // Checks ownership directly: role_on_space returns none once deleted.
    auto rows = co_await pool.query(
        "UPDATE spaces SET deleted_at = now() "
        "WHERE id = $1::uuid AND owner_id = $2::uuid AND deleted_at IS NULL RETURNING name",
        {std::string{sid}, actor.id});
    if (rows.rows.empty()) {
        auto still = co_await pool.query(
            "SELECT 1 FROM spaces WHERE id = $1::uuid AND owner_id = $2::uuid AND "
            "deleted_at IS NOT NULL",
            {std::string{sid}, actor.id});
        if (still.rows.empty()) {
            throw http::http_error{http::status::not_found, "Space not found"};
        }
        throw http::http_error{http::status::conflict, "Already deleted"};
    }
    // Grantees lose the space from their shared list: tell them why.
    const std::string space_name = *rows.rows[0].cells[0];
    auto grantees = co_await pool.query(
        "SELECT DISTINCT user_id::text FROM ("
        "  SELECT principal_id AS user_id FROM grants"
        "   WHERE space_id = $1::uuid AND principal_type = 'user'"
        "  UNION"
        "  SELECT gm.user_id FROM grants g"
        "   JOIN group_members gm ON g.principal_type = 'group' AND gm.group_id = g.principal_id"
        "   WHERE g.space_id = $1::uuid"
        ") ids JOIN users u ON u.id = ids.user_id AND u.deleted_at IS NULL",
        {std::string{sid}});
    std::vector<std::string> grantee_ids;
    grantee_ids.reserve(grantees.rows.size());
    for (const auto& row : grantees.rows) {
        grantee_ids.push_back(*row.cells[0]);
    }
    co_await notify_users(pool, grantee_ids, "space",
                          actor.username + " deleted the shared " + space_name,
                          "it is no longer shared with you", "", std::string{sid});
    co_return;
}

net::awaitable<void> hard_delete_space(db::pool& pool, store::store& storage,
                                       const auth::user& actor, std::string_view sid) {
    // Force delete only applies to spaces already inside the grace window:
    // same ownership check as soft delete (role_on_space is none once
    // deleted, so the owner_id match is the only workable one). The whole
    // delete is one transaction: the space's weight is read BEFORE the
    // cascade and un-billed in the same commit, or the owner's quota would
    // keep counting a space that no longer exists.
    co_await pool.with_transaction([&](db::session& tx) -> net::awaitable<void> {
        // State check FIRST: an aggregate without GROUP BY returns one row
        // even for a no-match WHERE, so usage must not double as the probe.
        auto still = co_await tx.query("SELECT (deleted_at IS NOT NULL)::int::text FROM spaces "
                                       "WHERE id = $1::uuid AND owner_id = $2::uuid",
                                       {std::string{sid}, actor.id});
        if (still.rows.empty()) {
            throw http::http_error{http::status::not_found, "Space not found"};
        }
        if (*still.rows[0].cells[0] == "0") {
            throw http::http_error{http::status::conflict, "Space is not deleted yet",
                                   "delete it first, then force delete"};
        }
        auto usage = co_await tx.query("SELECT COALESCE(SUM(v.size), 0)::text FROM nodes n "
                                       "LEFT JOIN versions v ON v.id = n.current_version_id "
                                       "WHERE n.space_id = $1::uuid AND n.deleted_at IS NULL",
                                       {std::string{sid}});
        auto del =
            co_await tx.query("DELETE FROM spaces WHERE id = $1::uuid AND owner_id = $2::uuid "
                              "AND deleted_at IS NOT NULL RETURNING owner_id::text",
                              {std::string{sid}, actor.id});
        if (del.rows.empty()) {
            throw http::http_error{http::status::not_found, "Space not found"};
        }
        co_await tx.query("UPDATE users SET used_bytes = used_bytes - $1 WHERE id = $2::uuid",
                          {*usage.rows[0].cells[0], *del.rows[0].cells[0]});
    });
    // Rows cascade with the space; gc() reconciles chunk refcounts against
    // the surviving reference tables and collects what is now unreferenced.
    co_await storage.gc();
    co_return;
}

net::awaitable<void> restore_space(db::pool& pool, const auth::user& actor, std::string_view sid) {
    const int grace = (co_await read_settings(pool)).space_grace_days;
    auto rows = co_await pool.query(
        "UPDATE spaces SET deleted_at = NULL "
        "WHERE id = $1::uuid AND owner_id = $2::uuid AND deleted_at IS NOT NULL "
        "AND deleted_at > now() - ($3::int * interval '1 day') RETURNING 1",
        {std::string{sid}, actor.id, std::to_string(grace)});
    if (rows.rows.empty()) {
        auto exists = co_await pool.query(
            "SELECT deleted_at < now() - ($3::int * interval '1 day') FROM spaces "
            "WHERE id = $1::uuid AND owner_id = $2::uuid AND deleted_at IS NOT NULL",
            {std::string{sid}, actor.id, std::to_string(grace)});
        if (exists.rows.empty()) {
            throw http::http_error{http::status::not_found, "Space not found"};
        }
        throw http::http_error{http::status::gone, "Grace period expired",
                               "the space was permanently deleted"};
    }
    co_return;
}

net::awaitable<space_info> rename_space(db::pool& pool, const auth::user& actor,
                                        std::string_view sid, std::string_view name) {
    validate_name(name);
    if ((co_await role_on_space(pool, actor, sid)) < access_role::owner) {
        throw http::http_error{http::status::forbidden, "Forbidden", "only the owner renames"};
    }
    auto rows = co_await pool.query(
        "UPDATE spaces SET name = $2 WHERE id = $1::uuid AND deleted_at IS NULL "
        "RETURNING id::text, name, retention_versions::text, "
        "(SELECT COALESCE(MAX(seq), 0) FROM journal WHERE space_id = $1::uuid)::text, "
        "created_at::text, kind",
        {std::string{sid}, std::string{name}});
    if (rows.rows.empty()) {
        throw http::http_error{http::status::not_found, "Space not found"};
    }
    co_return parse_space(rows.rows[0]);
}

net::awaitable<std::vector<deleted_space>> list_deleted_spaces(db::pool& pool,
                                                               const auth::user& actor) {
    const int grace = (co_await read_settings(pool)).space_grace_days;
    auto rows = co_await pool.query(
        "SELECT id::text, name, kind, deleted_at::text, "
        "CEIL(EXTRACT(EPOCH FROM (deleted_at + ($2::int * interval '1 day') - now())) / "
        "86400.0)::int::text "
        "FROM spaces WHERE owner_id = $1::uuid AND deleted_at IS NOT NULL "
        "AND deleted_at > now() - ($2::int * interval '1 day') "
        "ORDER BY deleted_at DESC",
        {actor.id, std::to_string(grace)});
    std::vector<deleted_space> out;
    for (const auto& row : rows.rows) {
        deleted_space s;
        s.id = *row.cells[0];
        s.name = *row.cells[1];
        s.kind = *row.cells[2];
        s.deleted_at = *row.cells[3];
        s.days_left = row.cells[4].has_value() ? std::max(0, std::stoi(*row.cells[4])) : 0;
        out.push_back(std::move(s));
    }
    co_return out;
}

// Un-bills a space's current-version weight from its owner. The caller must
// run it in the same transaction as (and before) the space delete — after
// the cascade the weight is unrecoverable.
net::awaitable<void> release_space_bytes(db::session& tx, std::string_view sid) {
    auto usage =
        co_await tx.query("SELECT s.owner_id::text, COALESCE(SUM(v.size), 0)::text FROM spaces s "
                          "LEFT JOIN nodes n ON n.space_id = s.id AND n.deleted_at IS NULL "
                          "LEFT JOIN versions v ON v.id = n.current_version_id "
                          "WHERE s.id = $1::uuid GROUP BY s.owner_id",
                          {std::string{sid}});
    if (usage.rows.empty()) {
        co_return;
    }
    co_await tx.query("UPDATE users SET used_bytes = used_bytes - $1 WHERE id = $2::uuid",
                      {*usage.rows[0].cells[1], *usage.rows[0].cells[0]});
}

net::awaitable<std::int64_t> purge_expired_spaces(db::pool& pool) {
    const int grace = (co_await read_settings(pool)).space_grace_days;
    std::int64_t purged = 0;
    co_await pool.with_transaction([&](db::session& tx) -> net::awaitable<void> {
        auto doomed = co_await tx.query("SELECT id::text FROM spaces WHERE deleted_at IS NOT NULL "
                                        "AND deleted_at <= now() - ($1::int * interval '1 day')",
                                        {std::to_string(grace)});
        for (const auto& row : doomed.rows) {
            co_await release_space_bytes(tx, *row.cells[0]);
        }
        auto res = co_await tx.query("DELETE FROM spaces WHERE deleted_at IS NOT NULL "
                                     "AND deleted_at <= now() - ($1::int * interval '1 day')",
                                     {std::to_string(grace)});
        purged = static_cast<std::int64_t>(res.affected);
    });
    co_return purged;
}

net::awaitable<std::int64_t> purge_expired_users(db::pool& pool) {
    const int grace = (co_await read_settings(pool)).user_grace_days;
    auto res = co_await pool.query("DELETE FROM users WHERE deleted_at IS NOT NULL "
                                   "AND deleted_at <= now() - ($1::int * interval '1 day')",
                                   {std::to_string(grace)});
    co_return static_cast<std::int64_t>(res.affected);
}

net::awaitable<std::int64_t> purge_expired_trash(db::pool& pool) {
    const int grace = (co_await read_settings(pool)).trash_grace_days;
    if (grace == 0) {
        co_return 0; // trash keeps everything until deleted manually
    }
    // Descendants of a trashed folder are unmarked but cascade with it.
    auto res = co_await pool.query("DELETE FROM nodes WHERE deleted_at IS NOT NULL "
                                   "AND deleted_at <= now() - ($1::int * interval '1 day')",
                                   {std::to_string(grace)});
    co_return static_cast<std::int64_t>(res.affected);
}

net::awaitable<std::int64_t> purge_expired_notifications(db::pool& pool) {
    // Notifications are transient pointers, not records; a month is plenty.
    auto res = co_await pool.query(
        "DELETE FROM notifications WHERE created_at <= now() - interval '30 days'");
    co_return static_cast<std::int64_t>(res.affected);
}

net::awaitable<space_info> get_space(db::pool& pool, const auth::user& actor,
                                     std::string_view sid) {
    if ((co_await role_on_space(pool, actor, sid)) < access_role::viewer) {
        // Deleted spaces 404 like unknown ones: their existence is owner-only.
        auto exists = co_await pool.query(
            "SELECT 1 FROM spaces WHERE id = $1::uuid AND deleted_at IS NULL", {std::string{sid}});
        if (exists.rows.empty()) {
            throw http::http_error{http::status::not_found, "Space not found"};
        }
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    auto rows = co_await pool.query(
        "SELECT s.id::text, s.name, s.retention_versions::text, "
        "(SELECT COALESCE(MAX(seq), 0) FROM journal WHERE space_id = s.id)::text, "
        "s.created_at::text, s.kind FROM spaces s WHERE s.id = $1::uuid",
        {std::string{sid}});
    if (rows.rows.empty()) {
        auto exists =
            co_await pool.query("SELECT 1 FROM spaces WHERE id = $1::uuid", {std::string{sid}});
        if (exists.rows.empty()) {
            throw http::http_error{http::status::not_found, "Space not found"};
        }
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    co_return parse_space(rows.rows[0]);
}

net::awaitable<node_info> mkdir(db::pool& pool, const auth::user& actor, std::string_view sid,
                                const std::optional<std::string>& parent_id,
                                std::string_view name) {
    validate_name(name);
    node_info created;
    if (parent_id.has_value()) {
        const node_info parent = co_await fetch_node(pool, *parent_id);
        if (parent.space_id != sid || !parent.is_dir || parent.trashed) {
            throw http::http_error{http::status::bad_request, "Invalid parent"};
        }
        if ((co_await role_on_node(pool, actor, parent)) < access_role::editor) {
            throw http::http_error{http::status::forbidden, "Forbidden",
                                   "editor access is required to create items here"};
        }
    } else if ((co_await role_on_space(pool, actor, sid)) < access_role::editor) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    co_await pool.with_transaction([&](db::session& tx) -> net::awaitable<void> {
        co_await tx.query("SELECT pg_advisory_xact_lock(hashtextextended($1, 0))",
                          {std::string{sid}});
        if (parent_id.has_value()) {
            auto parent = co_await tx.query(std::string{kNodeSelect} +
                                                "WHERE n.id = $1::uuid AND n.space_id = $2::uuid",
                                            {*parent_id, std::string{sid}});
            if (parent.rows.empty() || !parse_node(parent.rows[0]).is_dir ||
                parse_node(parent.rows[0]).trashed) {
                throw http::http_error{http::status::bad_request, "Invalid parent"};
            }
        }
        db::result inserted;
        try {
            inserted = co_await tx.query(
                "INSERT INTO nodes (space_id, parent_id, name, is_dir) VALUES ($1::uuid, "
                "$2::uuid, $3, true) RETURNING id::text",
                {std::string{sid}, parent_id, std::string{name}});
        } catch (const db::error& err) {
            if (err.sqlstate() == "23505") {
                throw http::http_error{http::status::conflict, "Name already exists"};
            }
            throw;
        }
        const std::string node_id = *inserted.rows[0].cells[0];
        co_await journal_append(tx, std::string{sid}, node_id, "created", std::string{name},
                                parent_id, std::nullopt, true, 0, actor.id);
        created.id = node_id;
        created.space_id = std::string{sid};
        created.parent_id = parent_id;
        created.name = std::string{name};
        created.is_dir = true;
        co_return;
    });
    co_return created;
}

net::awaitable<node_info> get_node(db::pool& pool, const auth::user& actor, std::string_view nid) {
    const node_info node = co_await fetch_node(pool, nid);
    if ((co_await role_on_node(pool, actor, node)) < access_role::viewer) {
        throw http::http_error{http::status::forbidden, "Forbidden", "no access to this item"};
    }
    co_return node;
}

net::awaitable<std::vector<node_info>> list_children(db::pool& pool, const auth::user& actor,
                                                     std::string_view sid,
                                                     const std::optional<std::string>& parent_id,
                                                     bool trashed_only) {
    if (trashed_only) {
        // The trash bin spans the whole space (it would leak other names to
        // grantees), so it stays owner-only.
        auto owner =
            co_await pool.query("SELECT 1 FROM spaces WHERE id = $1::uuid AND owner_id = $2::uuid",
                                {std::string{sid}, actor.id});
        if (owner.rows.empty()) {
            throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
        }
    } else if (parent_id.has_value()) {
        const node_info parent = co_await fetch_node(pool, *parent_id);
        if (parent.space_id != sid) {
            throw http::http_error{http::status::bad_request, "Invalid parent"};
        }
        if ((co_await role_on_node(pool, actor, parent)) < access_role::viewer) {
            throw http::http_error{http::status::forbidden, "Forbidden", "no access to this item"};
        }
    } else if ((co_await role_on_space(pool, actor, sid)) < access_role::viewer) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    // The trash bin spans the whole space: a trashed node keeps its parent,
    // which may itself be trashed.
    const std::string sql =
        trashed_only
            ? std::string{kNodeSelect} +
                  "WHERE n.space_id = $1::uuid AND n.deleted_at IS NOT NULL ORDER BY n.name"
            : std::string{kNodeSelect} +
                  "WHERE n.space_id = $1::uuid AND n.deleted_at IS NULL AND "
                  "n.parent_id IS NOT DISTINCT FROM $2::uuid ORDER BY n.name";
    const std::vector<std::optional<std::string>> params =
        trashed_only ? std::vector<std::optional<std::string>>{std::string{sid}}
                     : std::vector<std::optional<std::string>>{std::string{sid}, parent_id};
    auto rows = co_await pool.query(sql, params);
    std::vector<node_info> out;
    for (const auto& row : rows.rows) {
        out.push_back(parse_node(row));
    }
    co_return out;
}

net::awaitable<node_info> rename_node(db::pool& pool, const auth::user& actor, std::string_view nid,
                                      std::string_view new_name) {
    validate_name(new_name);
    node_info node = co_await fetch_node(pool, nid);
    if (node.trashed || co_await under_trashed_ancestor(pool, node)) {
        throw http::http_error{http::status::conflict, "Node is trashed",
                               "restore it before renaming it"};
    }
    if ((co_await role_on_node(pool, actor, node)) < access_role::editor) {
        throw http::http_error{http::status::forbidden, "Forbidden", "editor access is required"};
    }
    co_await pool.with_transaction([&](db::session& tx) -> net::awaitable<void> {
        co_await tx.query("SELECT pg_advisory_xact_lock(hashtextextended($1, 0))", {node.space_id});
        try {
            co_await tx.query("UPDATE nodes SET name = $1 WHERE id = $2::uuid",
                              {std::string{new_name}, node.id});
        } catch (const db::error& err) {
            if (err.sqlstate() == "23505") {
                throw http::http_error{http::status::conflict, "Name already exists"};
            }
            throw;
        }
        co_await journal_append(tx, node.space_id, node.id, "renamed", std::string{new_name},
                                node.parent_id, node.current_version_id, node.is_dir, node.size,
                                actor.id);
        co_return;
    });
    node.name = std::string{new_name};
    co_return node;
}

net::awaitable<node_info> move_node(db::pool& pool, const auth::user& actor, std::string_view nid,
                                    const std::optional<std::string>& new_parent_id) {
    node_info node = co_await fetch_node(pool, nid);
    if (co_await under_trashed_ancestor(pool, node)) {
        throw http::http_error{http::status::conflict, "Node is trashed",
                               "restore it before moving it"};
    }
    if ((co_await role_on_node(pool, actor, node)) < access_role::editor) {
        throw http::http_error{http::status::forbidden, "Forbidden", "editor access is required"};
    }
    if (new_parent_id.has_value()) {
        const node_info dest = co_await fetch_node(pool, *new_parent_id);
        if (!dest.is_dir || dest.trashed) {
            throw http::http_error{http::status::bad_request, "Invalid move target"};
        }
        if (co_await under_trashed_ancestor(pool, dest)) {
            throw http::http_error{http::status::bad_request, "Invalid move target"};
        }
        // A node must stay in its space: cross-space re-parenting would hide
        // it from both listings while billing the original owner.
        if (dest.space_id != node.space_id) {
            throw http::http_error{http::status::bad_request, "Invalid move target",
                                   "cannot move a node into a different space"};
        }
        if ((co_await role_on_node(pool, actor, dest)) < access_role::editor) {
            throw http::http_error{http::status::forbidden, "Forbidden",
                                   "editor access is required in the destination"};
        }
    } else if ((co_await role_on_space(pool, actor, node.space_id)) < access_role::editor) {
        throw http::http_error{http::status::forbidden, "Forbidden",
                               "editor access is required in the destination"};
    }
    co_await pool.with_transaction([&](db::session& tx) -> net::awaitable<void> {
        co_await tx.query("SELECT pg_advisory_xact_lock(hashtextextended($1, 0))", {node.space_id});
        // Cycle check inside the space lock: running it before the
        // transaction left a window for a concurrent move to build a cycle.
        if (new_parent_id.has_value()) {
            std::optional<std::string> cursor = new_parent_id;
            while (cursor.has_value()) {
                if (*cursor == node.id) {
                    throw http::http_error{http::status::bad_request, "Invalid move",
                                           "cannot move a node into its own subtree"};
                }
                auto up = co_await tx.query("SELECT parent_id::text FROM nodes WHERE id = $1::uuid",
                                            {*cursor});
                cursor = up.rows.empty() ? std::nullopt : up.rows[0].cells[0];
            }
        }
        try {
            co_await tx.query("UPDATE nodes SET parent_id = $1::uuid WHERE id = $2::uuid",
                              {new_parent_id, node.id});
        } catch (const db::error& err) {
            if (err.sqlstate() == "23505") {
                throw http::http_error{http::status::conflict, "Name already exists"};
            }
            throw;
        }
        co_await journal_append(tx, node.space_id, node.id, "moved", node.name, new_parent_id,
                                node.current_version_id, node.is_dir, node.size, actor.id);
        co_return;
    });
    node.parent_id = new_parent_id;
    co_return node;
}

// Quota weight of the node's subtree: the CURRENT version of every live
// node — the same quantity commits charge (size - old_size per version), so
// trashing and restoring refund exactly what was billed. Summing all
// versions here let every re-commit multiply a refund. Must run inside the
// space lock like its callers.
net::awaitable<std::int64_t> subtree_version_bytes(db::session& tx, const std::string& nid) {
    auto rows = co_await tx.query("WITH RECURSIVE sub(id) AS ("
                                  "  SELECT id FROM nodes WHERE id = $1::uuid"
                                  "  UNION ALL"
                                  "  SELECT c.id FROM nodes c JOIN sub ON c.parent_id = sub.id"
                                  ") SELECT COALESCE(sum(v.size), 0) FROM nodes n "
                                  "JOIN versions v ON v.id = n.current_version_id "
                                  "WHERE n.id IN (SELECT id FROM sub) AND n.deleted_at IS NULL",
                                  {nid});
    co_return rows.rows.empty() ? 0 : std::stoll(*rows.rows[0].cells[0]);
}

net::awaitable<node_info> trash_node(db::pool& pool, const auth::user& actor,
                                     std::string_view nid) {
    node_info node = co_await fetch_node(pool, nid);
    if (node.trashed || co_await under_trashed_ancestor(pool, node)) {
        // A child of a trashed folder was already refunded with the folder:
        // trashing it again would bill negative bytes.
        throw http::http_error{http::status::conflict, "Already trashed"};
    }
    if ((co_await role_on_node(pool, actor, node)) < access_role::editor) {
        throw http::http_error{http::status::forbidden, "Forbidden", "editor access is required"};
    }
    auto billing = co_await pool.query("SELECT owner_id::text FROM spaces WHERE id = $1::uuid",
                                       {node.space_id});
    const std::string billing_id = *billing.rows[0].cells[0];
    co_await pool.with_transaction([&](db::session& tx) -> net::awaitable<void> {
        co_await tx.query("SELECT pg_advisory_xact_lock(hashtextextended($1, 0))", {node.space_id});
        auto res = co_await tx.query(
            "UPDATE nodes SET deleted_at = now() WHERE id = $1::uuid AND deleted_at IS NULL",
            {node.id});
        if (res.affected != 1) {
            throw http::http_error{http::status::conflict, "Already trashed"};
        }
        const auto bytes = node.is_dir ? co_await subtree_version_bytes(tx, node.id) : node.size;
        co_await tx.query("UPDATE users SET used_bytes = used_bytes - $1 WHERE id = $2::uuid",
                          {std::to_string(bytes), billing_id});
        co_await journal_append(tx, node.space_id, node.id, "trashed", node.name, node.parent_id,
                                node.current_version_id, node.is_dir, node.size, actor.id);
        co_return;
    });
    node.trashed = true;
    co_return node;
}

net::awaitable<node_info> restore_node(db::pool& pool, const auth::user& actor,
                                       std::string_view nid) {
    node_info node = co_await fetch_node(pool, nid);
    if (!node.trashed) {
        throw http::http_error{http::status::conflict, "Not trashed"};
    }
    if (co_await under_trashed_ancestor(pool, node)) {
        // Restoring under a trashed folder re-bills bytes the folder's trash
        // refund handed back, and the result stays invisible.
        throw http::http_error{http::status::conflict, "Parent folder is trashed",
                               "restore the parent folder first"};
    }
    if ((co_await role_on_node(pool, actor, node)) < access_role::editor) {
        throw http::http_error{http::status::forbidden, "Forbidden", "editor access is required"};
    }
    auto billing = co_await pool.query("SELECT owner_id::text FROM spaces WHERE id = $1::uuid",
                                       {node.space_id});
    const std::string billing_id = *billing.rows[0].cells[0];
    co_await pool.with_transaction([&](db::session& tx) -> net::awaitable<void> {
        co_await tx.query("SELECT pg_advisory_xact_lock(hashtextextended($1, 0))", {node.space_id});
        try {
            co_await tx.query(
                "UPDATE nodes SET deleted_at = NULL WHERE id = $1::uuid AND deleted_at IS NOT "
                "NULL",
                {node.id});
        } catch (const db::error& err) {
            if (err.sqlstate() == "23505") {
                throw http::http_error{http::status::conflict,
                                       "Name already exists at the restore location"};
            }
            throw;
        }
        // Mirrors trash_node: restoring a folder re-bills its whole subtree.
        const auto bytes = node.is_dir ? co_await subtree_version_bytes(tx, node.id) : node.size;
        co_await tx.query("UPDATE users SET used_bytes = used_bytes + $1 WHERE id = $2::uuid",
                          {std::to_string(bytes), billing_id});
        co_await journal_append(tx, node.space_id, node.id, "restored", node.name, node.parent_id,
                                node.current_version_id, node.is_dir, node.size, actor.id);
        co_return;
    });
    node.trashed = false;
    co_return node;
}

net::awaitable<void> hard_delete_node(db::pool& pool, store::store& storage,
                                      const auth::user& actor, std::string_view nid) {
    node_info node = co_await fetch_node(pool, nid);
    if (!node.trashed) {
        throw http::http_error{http::status::conflict, "Node is not trashed",
                               "trash the item first, then delete it forever"};
    }
    if ((co_await role_on_node(pool, actor, node)) < access_role::editor) {
        throw http::http_error{http::status::forbidden, "Forbidden", "editor access is required"};
    }
    // Billing was already settled when the node was trashed; descendants and
    // dependent rows (versions, journal, shares, photo meta) cascade.
    co_await pool.with_transaction([&](db::session& tx) -> net::awaitable<void> {
        auto res = co_await tx.query(
            "DELETE FROM nodes WHERE id = $1::uuid AND deleted_at IS NOT NULL", {node.id});
        if (res.affected != 1) {
            throw http::http_error{http::status::conflict, "Node is not trashed"};
        }
        co_await journal_append(tx, node.space_id, node.id, "purged", node.name, node.parent_id,
                                node.current_version_id, node.is_dir, node.size, actor.id);
        co_return;
    });
    co_await storage.gc();
    co_return;
}

net::awaitable<std::vector<trash_entry>> list_trash(db::pool& pool, const auth::user& actor) {
    const int grace = (co_await read_settings(pool)).trash_grace_days;
    // Every trashed node in every live space the caller owns, with the owning
    // space's name for display and a retention countdown (-1 when disabled).
    auto rows = co_await pool.query(
        "SELECT n.id::text, n.space_id::text, n.parent_id::text, n.name, n.is_dir::int, "
        "n.current_version_id::text, COALESCE((SELECT size FROM versions WHERE id = "
        "n.current_version_id), 0)::text, (n.deleted_at IS NOT NULL)::int, n.created_at::text, "
        "CASE WHEN $1::int = 0 THEN -1 ELSE GREATEST(0, CEIL(EXTRACT(EPOCH FROM "
        "(n.deleted_at + make_interval(days => $1::int) - now())) / 86400))::int END, "
        "s.name FROM nodes n JOIN spaces s ON s.id = n.space_id "
        "WHERE s.owner_id = $2::uuid AND s.deleted_at IS NULL AND n.deleted_at IS NOT NULL "
        "ORDER BY s.name, n.name",
        params_of(std::to_string(grace), actor.id));
    std::vector<trash_entry> out;
    for (const auto& row : rows.rows) {
        trash_entry entry;
        entry.node = parse_node(row);
        entry.days_left = std::stoll(row.cells[9].value_or("-1"));
        entry.space_name = row.cells[10].value_or("");
        out.push_back(std::move(entry));
    }
    co_return out;
}

net::awaitable<commit_result> commit(db::pool& pool, const auth::user& actor, std::string_view sid,
                                     const commit_request& request) {
    // An empty file is a zero-chunk manifest; anything else needs content.
    if ((request.chunks.empty()) != (request.size == 0)) {
        throw http::http_error{http::status::bad_request, "Invalid manifest",
                               "chunk count and size disagree"};
    }
    std::uint64_t offset_check = 0;
    for (const auto& chunk : request.chunks) {
        if (chunk.hash_hex.size() != 64 || chunk.offset != offset_check || chunk.size == 0 ||
            offset_check > std::numeric_limits<std::uint64_t>::max() - chunk.size) {
            throw http::http_error{http::status::bad_request, "Invalid manifest",
                                   "chunks must be contiguous, ordered and hash-addressed"};
        }
        offset_check += chunk.size;
    }
    if (offset_check != request.size) {
        throw http::http_error{http::status::bad_request, "Invalid manifest",
                               "chunk sizes do not sum to the declared size"};
    }

    // For re-commits the space comes from the node; sid is only for creation.
    std::string space_id{sid};
    if (request.node_id.has_value()) {
        const node_info target = co_await fetch_node(pool, *request.node_id);
        space_id = target.space_id;
        if ((co_await role_on_node(pool, actor, target)) < access_role::editor) {
            throw http::http_error{http::status::forbidden, "Forbidden",
                                   "editor access is required"};
        }
    } else if (request.parent_id.has_value()) {
        const node_info parent = co_await fetch_node(pool, *request.parent_id);
        if (parent.space_id != space_id) {
            throw http::http_error{http::status::bad_request, "Invalid parent"};
        }
        if ((co_await role_on_node(pool, actor, parent)) < access_role::editor) {
            throw http::http_error{http::status::forbidden, "Forbidden",
                                   "editor access is required"};
        }
    } else if ((co_await role_on_space(pool, actor, space_id)) < access_role::editor) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    // Grantees upload into the owner's quota, not their own.
    auto billing =
        co_await pool.query("SELECT owner_id::text FROM spaces WHERE id = $1::uuid", {space_id});
    const std::string billing_id = *billing.rows[0].cells[0];

    commit_result result;
    co_await pool.with_transaction([&](db::session& tx) -> net::awaitable<void> {
        co_await tx.query("SELECT pg_advisory_xact_lock(hashtextextended($1, 0))", {space_id});

        std::optional<std::string> old_version;
        std::optional<std::string> parent_id = request.parent_id;
        std::int64_t old_size = 0;

        if (request.node_id.has_value()) {
            auto node = co_await tx.query(std::string{kNodeSelect} +
                                              "WHERE n.id = $1::uuid AND n.space_id = $2::uuid",
                                          {*request.node_id, space_id});
            if (node.rows.empty() || parse_node(node.rows[0]).is_dir) {
                throw http::http_error{http::status::not_found, "File node not found"};
            }
            const node_info current = parse_node(node.rows[0]);
            if (current.trashed || co_await under_trashed_ancestor(pool, current)) {
                throw http::http_error{http::status::conflict, "Node is trashed",
                                       "restore it before committing"};
            }
            parent_id = current.parent_id;
            old_version = current.current_version_id;
            old_size = current.size;
            result.node = current;

            if (request.base_version.has_value() && old_version != request.base_version &&
                old_version.has_value()) {
                // A second conflict on the same node the same day would collide
                // with the first copy's name (unique over live nodes), so a
                // random slice is appended until the name is free — checked
                // BEFORE the insert, the unique index offers no retry.
                const std::string base =
                    (request.name.empty() ? current.name : request.name) + conflict_suffix();
                std::string copy_name = base;
                for (int attempt = 0; attempt < 8; ++attempt) {
                    const auto clash = co_await tx.query(
                        "SELECT 1 FROM nodes WHERE space_id = $1::uuid AND parent_id IS NOT "
                        "DISTINCT FROM $2::uuid AND name = $3 AND deleted_at IS NULL",
                        {space_id, parent_id, copy_name});
                    if (clash.rows.empty()) {
                        break;
                    }
                    auto salt =
                        co_await tx.query("SELECT substr(gen_random_uuid()::text, 1, 8)", {});
                    copy_name = base.substr(0, base.size() - conflict_suffix().size()) + "-" +
                                *salt.rows[0].cells[0] + conflict_suffix();
                }
                auto node_row =
                    co_await tx.query("INSERT INTO nodes (space_id, parent_id, name, is_dir) "
                                      "VALUES ($1::uuid, $2::uuid, $3, false) RETURNING id::text",
                                      {space_id, parent_id, copy_name});
                const std::string copy_node = *node_row.rows[0].cells[0];
                auto version =
                    co_await tx.query("INSERT INTO versions (node_id, size, creator_id) VALUES "
                                      "($1::uuid, $2, $3::uuid) RETURNING id::text",
                                      {copy_node, std::to_string(old_size), actor.id});
                const std::string copy_version = *version.rows[0].cells[0];
                // The copy gets its OWN version row referencing the same
                // chunks: aliasing the original node's version would make
                // retention and trash purge fail on the foreign key forever.
                co_await tx.query(
                    "INSERT INTO chunk_refs (version_id, chunk_id, idx, plain_offset, size) "
                    "SELECT $1::uuid, chunk_id, idx, plain_offset, size FROM chunk_refs "
                    "WHERE version_id = $2::uuid",
                    {copy_version, *old_version});
                co_await tx.query(
                    "UPDATE chunks c SET refcount = c.refcount + sub.n FROM "
                    "(SELECT chunk_id, count(*) AS n FROM chunk_refs WHERE version_id = $1::uuid "
                    "GROUP BY chunk_id) sub WHERE c.hash = sub.chunk_id",
                    {copy_version});
                co_await tx.query(
                    "UPDATE nodes SET current_version_id = $1::uuid WHERE id = $2::uuid",
                    {copy_version, copy_node});
                co_await journal_append(tx, space_id, copy_node, "committed", copy_name, parent_id,
                                        copy_version, false, old_size, actor.id);
                result.conflict_copied = true;
                old_size = 0; // the copy keeps accounting for the old bytes
            }
        } else {
            if (request.name.empty()) {
                throw http::http_error{http::status::bad_request, "Missing file name"};
            }
            validate_name(request.name);
            if (parent_id.has_value()) {
                auto parent = co_await tx.query(
                    std::string{kNodeSelect} + "WHERE n.id = $1::uuid AND n.space_id = $2::uuid",
                    {*parent_id, space_id});
                if (parent.rows.empty() || !parse_node(parent.rows[0]).is_dir ||
                    parse_node(parent.rows[0]).trashed) {
                    throw http::http_error{http::status::bad_request, "Invalid parent"};
                }
                // Creating under a trashed folder would bill bytes that the
                // folder's trash refund already handed back.
                if (co_await under_trashed_ancestor(pool, parse_node(parent.rows[0]))) {
                    throw http::http_error{http::status::bad_request, "Invalid parent"};
                }
            }
        }

        // One existence probe for the whole manifest instead of a round trip
        // per chunk. Declared per-chunk sizes must match the stored chunks:
        // the client's numbers are what billing uses, and trusting them let
        // a gigabyte of storage pass for a few declared bytes.
        {
            std::string hashes;
            std::string sizes;
            for (const auto& chunk : request.chunks) {
                if (!hashes.empty()) {
                    hashes += ',';
                    sizes += ',';
                }
                hashes += chunk.hash_hex;
                sizes += std::to_string(chunk.size);
            }
            auto known = co_await tx.query(
                "SELECT count(*) = cardinality($1::text[]) FROM unnest($1::text[], "
                "$2::bigint[]) AS t(h, s) "
                "JOIN chunks ON chunks.hash = decode(h, 'hex') AND chunks.size = s",
                {"{" + hashes + "}", "{" + sizes + "}"});
            if (known.rows.empty() || *known.rows[0].cells[0] != "t") {
                throw http::http_error{http::status::precondition_failed, "Unknown chunk",
                                       "upload all chunks before committing"};
            }
        }

        if (result.node.id.empty()) {
            auto created =
                co_await tx.query("INSERT INTO nodes (space_id, parent_id, name, is_dir) "
                                  "VALUES ($1::uuid, $2::uuid, $3, false) RETURNING id::text",
                                  {space_id, parent_id, request.name});
            result.node.id = *created.rows[0].cells[0];
            result.node.space_id = space_id;
            result.node.parent_id = parent_id;
            result.node.name = request.name;
        }

        auto version = co_await tx.query(
            "INSERT INTO versions (node_id, size, creator_id) VALUES ($1::uuid, $2, $3::uuid) "
            "RETURNING id::text",
            {result.node.id, std::to_string(request.size), actor.id});
        const std::string version_id = *version.rows[0].cells[0];
        co_await tx.query("UPDATE nodes SET current_version_id = $1::uuid WHERE id = $2::uuid",
                          {version_id, result.node.id});

        // Multi-row ref insert + one batched refcount bump: a 1000-chunk
        // manifest used to cost 2000 sequential queries under the space lock.
        if (!request.chunks.empty()) {
            std::string hashes;
            std::string idxs;
            std::string offsets;
            std::string sizes;
            for (std::size_t i = 0; i < request.chunks.size(); ++i) {
                if (i > 0) {
                    hashes += ',';
                    idxs += ',';
                    offsets += ',';
                    sizes += ',';
                }
                hashes += request.chunks[i].hash_hex;
                idxs += std::to_string(i);
                offsets += std::to_string(request.chunks[i].offset);
                sizes += std::to_string(request.chunks[i].size);
            }
            co_await tx.query(
                "INSERT INTO chunk_refs (version_id, chunk_id, idx, plain_offset, size) "
                "SELECT $1::uuid, decode(h, 'hex'), i, o, s FROM "
                "unnest($2::text[], $3::int[], $4::bigint[], $5::bigint[]) AS t(h, i, o, s)",
                {version_id, "{" + hashes + "}", "{" + idxs + "}", "{" + offsets + "}",
                 "{" + sizes + "}"});
            // One bump per reference row (a manifest may repeat a hash):
            // retention decrements once per chunk_refs row, so the counter
            // must count rows or pruning trips the CHECK (refcount >= 0).
            co_await tx.query(
                "UPDATE chunks c SET refcount = c.refcount + sub.n FROM "
                "(SELECT chunk_id, count(*) AS n FROM chunk_refs WHERE version_id = $1::uuid "
                "GROUP BY chunk_id) sub WHERE c.hash = sub.chunk_id",
                {version_id});
        }

        // Atomic charge: the quota condition rides the UPDATE, so concurrent
        // commits (the advisory lock is per space, billing is per user)
        // cannot both squeeze past a nearly-full budget.
        const auto charged = co_await tx.query(
            "UPDATE users SET used_bytes = used_bytes + $1 WHERE id = $2::uuid "
            "AND (quota_bytes = 0 OR used_bytes + $1::bigint <= quota_bytes) RETURNING 1",
            {std::to_string(static_cast<std::int64_t>(request.size) - old_size), billing_id});
        if (charged.rows.empty()) {
            throw http::http_error{http::status::payload_too_large, "Quota exceeded",
                                   "commit would exceed the storage quota"};
        }

        co_await journal_append(tx, space_id, result.node.id, "committed", result.node.name,
                                parent_id, version_id, false,
                                static_cast<std::int64_t>(request.size), actor.id);
        result.version_id = version_id;
        result.node.current_version_id = version_id;
        result.node.size = static_cast<std::int64_t>(request.size);
        co_return;
    });
    co_return result;
}

net::awaitable<std::vector<version_info>> list_versions(db::pool& pool, const auth::user& actor,
                                                        std::string_view nid) {
    const node_info node = co_await get_node(pool, actor, nid);
    auto rows = co_await pool.query(
        "SELECT id::text, size::text, created_at::text FROM versions WHERE node_id = $1::uuid "
        "ORDER BY created_at DESC, id",
        {node.id});
    std::vector<version_info> out;
    for (const auto& row : rows.rows) {
        out.push_back(version_info{
            .id = *row.cells[0], .size = std::stoll(*row.cells[1]), .created_at = *row.cells[2]});
    }
    co_return out;
}

net::awaitable<std::vector<std::byte>> node_content(db::pool& pool, store::store& storage,
                                                    const auth::user& actor, std::string_view nid) {
    const node_info node = co_await get_node(pool, actor, nid);
    co_return co_await content_of(pool, storage, node);
}

// Chunk hashes of the node's current version, in assembly order.
net::awaitable<std::vector<std::string>> content_hashes(db::pool& pool, const node_info& node) {
    if (node.is_dir || !node.current_version_id.has_value()) {
        throw http::http_error{http::status::conflict, "No content",
                               "directories and empty nodes have no content"};
    }
    auto rows = co_await pool.query(
        "SELECT encode(chunk_id, 'hex') FROM chunk_refs WHERE version_id = $1::uuid ORDER BY idx",
        {*node.current_version_id});
    std::vector<std::string> out;
    out.reserve(rows.rows.size());
    for (const auto& row : rows.rows) {
        out.push_back(*row.cells[0]);
    }
    co_return out;
}

// For callers that already fetched (and access-checked) the node.
net::awaitable<std::vector<std::byte>> content_of(db::pool& pool, store::store& storage,
                                                  const node_info& node) {
    std::vector<std::byte> out;
    out.reserve(static_cast<std::size_t>(node.size));
    for (const auto& hash : co_await content_hashes(pool, node)) {
        auto chunk = co_await storage.get(hash);
        out.insert(out.end(), chunk.begin(), chunk.end());
    }
    co_return out;
}

net::awaitable<std::vector<journal_entry>> pull_changes(db::pool& pool, const auth::user& actor,
                                                        std::string_view sid, std::int64_t cursor,
                                                        std::int64_t limit) {
    auto owner =
        co_await pool.query("SELECT 1 FROM spaces WHERE id = $1::uuid AND owner_id = $2::uuid",
                            {std::string{sid}, actor.id});
    if (owner.rows.empty()) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    // A negative or absurd limit would return the whole journal in one go.
    limit = std::clamp<std::int64_t>(limit, 1, 1000);
    auto rows = co_await pool.query(
        "SELECT seq::text, node_id::text, kind, name, parent_id::text, version_id::text, "
        "is_dir::int, size::text, ts::text FROM journal WHERE space_id = $1::uuid AND seq > $2 "
        "ORDER BY seq LIMIT $3::bigint",
        {std::string{sid}, std::to_string(cursor), std::to_string(limit)});
    std::vector<journal_entry> out;
    for (const auto& row : rows.rows) {
        journal_entry entry;
        entry.seq = std::stoll(*row.cells[0]);
        entry.node_id = *row.cells[1];
        entry.kind = *row.cells[2];
        entry.name = *row.cells[3];
        entry.parent_id = row.cells[4];
        entry.version_id = row.cells[5];
        entry.is_dir = *row.cells[6] == "1";
        entry.size = std::stoll(*row.cells[7]);
        entry.ts = *row.cells[8];
        out.push_back(std::move(entry));
    }
    co_return out;
}

net::awaitable<std::uint64_t> enforce_retention_all(db::pool& pool, store::store& storage) {
    auto spaces = co_await pool.query("SELECT id::text, retention_versions::text FROM spaces");
    std::uint64_t removed = 0;
    for (const auto& space : spaces.rows) {
        const std::string sid = *space.cells[0];
        const std::int64_t keep = std::stoll(*space.cells[1]);
        if (keep == 0) {
            continue;
        }
        auto stale = co_await pool.query(
            "SELECT id FROM (SELECT v.id, row_number() OVER (PARTITION BY v.node_id ORDER BY "
            "v.created_at DESC, v.id) AS rn FROM versions v JOIN nodes n ON n.id = v.node_id "
            "WHERE n.space_id = $1::uuid AND v.id <> n.current_version_id) ranked "
            "WHERE ranked.rn >= $2",
            {sid, std::to_string(keep)});
        for (const auto& row : stale.rows) {
            const std::string vid = *row.cells[0];
            auto refs = co_await pool.query(
                "SELECT encode(chunk_id, 'hex') FROM chunk_refs WHERE version_id = $1::uuid",
                {vid});
            co_await pool.query("DELETE FROM versions WHERE id = $1::uuid", {vid});
            for (const auto& ref : refs.rows) {
                co_await storage.dec_ref(*ref.cells[0]);
            }
            ++removed;
        }
    }
    co_await storage.gc();
    co_return removed;
}

namespace {

share_info parse_share(const db::row& row) {
    share_info info;
    info.id = *row.cells[0];
    info.node_id = *row.cells[1];
    info.perms = *row.cells[2];
    info.has_password = row.cells[3].has_value();
    info.expires_at = row.cells[4];
    info.created_at = *row.cells[5];
    return info;
}

constexpr const char* kShareSelect =
    "SELECT s.id::text, s.node_id::text, s.perms, s.password_hash, s.expires_at::text, "
    "s.created_at::text FROM shares s ";

} // namespace

net::awaitable<share_info> create_share(db::pool& pool, const auth::user& actor,
                                        std::string_view nid, std::string_view perms,
                                        std::optional<std::chrono::seconds> ttl,
                                        const std::optional<std::string>& password) {
    // Public links are read-only; writing requires an accountable grant.
    if (perms != "read") {
        throw http::http_error{http::status::bad_request, "Invalid perms",
                               "public links are read-only; share with a user or group instead"};
    }
    if (password.has_value() && (password->size() < 4 || password->size() > 1024)) {
        throw http::http_error{http::status::bad_request, "Invalid password",
                               "share password must be 4..1024 characters"};
    }
    // Anyone who can open the node can publish a read-only link to it.
    const node_info node = co_await get_node(pool, actor, nid);

    const std::string token = auth::new_session_token();
    std::optional<std::string> pass_hash;
    if (password.has_value()) {
        pass_hash = auth::hash_password(*password);
    }
    std::optional<std::string> expires;
    if (ttl.has_value()) {
        expires = std::to_string(ttl->count());
    }

    auto rows = co_await pool.query(
        "INSERT INTO shares (node_id, created_by, perms, link_token_hash, password_hash, "
        "expires_at) VALUES ($1::uuid, $2::uuid, $3, $4, $5, CASE WHEN $6::bigint IS NULL THEN "
        "NULL ELSE now() + ($6::bigint * interval '1 second') END) "
        "RETURNING id::text, node_id::text, perms, password_hash, expires_at::text, "
        "created_at::text",
        {node.id, actor.id, std::string{perms}, auth::sha256_hex(token), pass_hash, expires});
    share_info created = parse_share(rows.rows[0]);
    created.link_token = token;
    co_return created;
}

net::awaitable<std::vector<share_info>> list_shares(db::pool& pool, const auth::user& actor,
                                                    std::string_view nid) {
    const node_info node = co_await get_node(pool, actor, nid);
    // Your own links, plus everyone's when you own the space.
    auto rows = co_await pool.query(
        std::string{kShareSelect} +
            "WHERE s.node_id = $1::uuid AND (s.created_by = $2::uuid OR EXISTS (SELECT 1 FROM "
            "spaces WHERE id = $3::uuid AND owner_id = $2::uuid)) ORDER BY s.created_at",
        {node.id, actor.id, node.space_id});
    std::vector<share_info> out;
    for (const auto& row : rows.rows) {
        out.push_back(parse_share(row));
    }
    co_return out;
}

net::awaitable<void> revoke_share(db::pool& pool, const auth::user& actor, std::string_view id) {
    // A link belongs to whoever made it; the space owner can revoke any.
    auto rows = co_await pool.query(
        "DELETE FROM shares s WHERE s.id = $1::uuid AND (s.created_by = $2::uuid OR EXISTS "
        "(SELECT 1 FROM nodes n JOIN spaces sp ON sp.id = n.space_id WHERE n.id = s.node_id AND "
        "sp.owner_id = $2::uuid)) RETURNING s.id",
        {std::string{id}, actor.id});
    if (rows.rows.empty()) {
        auto exists =
            co_await pool.query("SELECT 1 FROM shares WHERE id = $1::uuid", {std::string{id}});
        if (exists.rows.empty()) {
            throw http::http_error{http::status::not_found, "Share not found"};
        }
        throw http::http_error{http::status::forbidden, "Forbidden", "not your share"};
    }
    co_return;
}

namespace {

// Token -> share row + node, honoring expiry. Shares on soft-deleted spaces
// stop resolving here, so every share route inherits the rule.
net::awaitable<db::result> token_share_rows(db::pool& pool, std::string_view token) {
    const std::string token_hash = auth::sha256_hex(std::string{token});
    auto rows = co_await pool.query(
        std::string{kShareSelect} +
            "JOIN nodes rn ON rn.id = s.node_id JOIN spaces sp ON sp.id = rn.space_id "
            "AND sp.deleted_at IS NULL "
            "WHERE s.link_token_hash = $1 AND (s.expires_at IS NULL OR s.expires_at > now())",
        {token_hash});
    if (rows.rows.empty()) {
        auto expired = co_await pool.query(
            "SELECT 1 FROM shares WHERE link_token_hash = $1 AND expires_at <= now()",
            {token_hash});
        if (!expired.rows.empty()) {
            throw http::http_error{http::status::gone, "Share link expired"};
        }
        throw http::http_error{http::status::not_found, "Share not found"};
    }
    co_return rows;
}

net::awaitable<void> check_share_password(db::pool& pool, const db::result& rows,
                                          const std::optional<std::string>& password) {
    const bool needs = rows.rows[0].cells[3].has_value();
    if (!needs) {
        co_return;
    }
    if (!password.has_value()) {
        throw http::http_error{http::status::unauthorized, "Password required",
                               "this share is protected"};
    }
    // argon2 on the pool's worker threads — this path is unauthenticated.
    const bool verified = co_await net::co_spawn(
        pool.worker_executor(),
        [&]() -> net::awaitable<bool> {
            co_return auth::verify_password(*password, *rows.rows[0].cells[3]);
        },
        net::use_awaitable);
    if (!verified) {
        throw http::http_error{http::status::forbidden, "Wrong password"};
    }
}

// nid must live inside the share's subtree (walk parents, bounded by tree depth).
net::awaitable<std::string> require_in_subtree(db::pool& pool, const std::string& root_id,
                                               std::string_view nid) {
    std::string cursor{nid};
    for (int depth = 0; depth < 256 && !cursor.empty(); ++depth) {
        if (cursor == root_id) {
            co_return cursor;
        }
        auto up =
            co_await pool.query("SELECT parent_id::text FROM nodes WHERE id = $1::uuid", {cursor});
        if (up.rows.empty() || !up.rows[0].cells[0].has_value()) {
            break;
        }
        cursor = *up.rows[0].cells[0];
    }
    throw http::http_error{http::status::forbidden, "Outside the shared tree"};
}

// Descendants of a trashed folder keep their own flags clear, so a node id
// from an old listing would still serve bytes after the owner trashed the
// folder above it. Walk the ancestor chain instead of trusting the flag.
net::awaitable<void> require_not_trashed(db::pool& pool, std::string_view nid) {
    auto rows = co_await pool.query(
        "WITH RECURSIVE up(id, parent_id) AS ("
        "  SELECT id, parent_id FROM nodes WHERE id = $1::uuid"
        "  UNION"
        "  SELECT n.id, n.parent_id FROM nodes n JOIN up c ON n.id = c.parent_id"
        ") SELECT 1 FROM up JOIN nodes d ON d.id = up.id WHERE d.deleted_at IS NOT NULL LIMIT 1",
        {std::string{nid}});
    if (!rows.rows.empty()) {
        throw http::http_error{http::status::gone, "Content was removed",
                               "the shared item or one of its folders is trashed"};
    }
}

} // namespace

net::awaitable<share_view> resolve_share(db::pool& pool, std::string_view token,
                                         const std::optional<std::string>& password) {
    auto rows = co_await token_share_rows(pool, token);
    share_view view;
    view.share = parse_share(rows.rows[0]);
    view.node = co_await fetch_node(pool, view.share.node_id);
    if (view.node.trashed) {
        throw http::http_error{http::status::gone, "Shared item was deleted"};
    }
    view.locked = view.share.has_password;
    if (view.locked && password.has_value()) {
        try {
            co_await check_share_password(pool, rows, password);
            view.locked = false;
        } catch (const http::http_error&) {
            // wrong password: stays locked so the page can show the unlock form
        }
    }
    co_return view;
}

net::awaitable<share_view> unlock_share(db::pool& pool, std::string_view token,
                                        std::string_view password) {
    auto rows = co_await token_share_rows(pool, token);
    co_await check_share_password(pool, rows, std::string{password});
    share_view view;
    view.share = parse_share(rows.rows[0]);
    view.node = co_await fetch_node(pool, view.share.node_id);
    view.locked = false;
    co_return view;
}

net::awaitable<std::vector<node_info>> share_children(db::pool& pool, std::string_view token,
                                                      const std::optional<std::string>& parent_id,
                                                      const std::optional<std::string>& password) {
    auto rows = co_await token_share_rows(pool, token);
    co_await check_share_password(pool, rows, password);
    const std::string root_id = *rows.rows[0].cells[1];
    const std::string effective_parent = parent_id.value_or(root_id);
    (void)co_await require_in_subtree(pool, root_id, effective_parent);
    co_await require_not_trashed(pool, effective_parent);

    // A shared file lists itself; only directories have children.
    const node_info root_node = co_await fetch_node(pool, root_id);
    if (!root_node.is_dir) {
        co_return std::vector<node_info>{root_node};
    }

    auto children = co_await pool.query(
        std::string{kNodeSelect} +
            "WHERE n.space_id = (SELECT space_id FROM nodes WHERE id = $1::uuid) AND "
            "n.deleted_at IS NULL AND n.parent_id = $1::uuid ORDER BY n.is_dir DESC, n.name",
        {effective_parent});
    std::vector<node_info> out;
    for (const auto& row : children.rows) {
        out.push_back(parse_node(row));
    }
    co_return out;
}

// Access checks for one node of an unlocked share; the streaming and
// buffered paths share it.
net::awaitable<node_info> share_node(db::pool& pool, std::string_view token, std::string_view nid,
                                     const std::optional<std::string>& password) {
    auto rows = co_await token_share_rows(pool, token);
    co_await check_share_password(pool, rows, password);
    const std::string root_id = *rows.rows[0].cells[1];
    (void)co_await require_in_subtree(pool, root_id, nid);
    co_await require_not_trashed(pool, nid);
    co_return co_await fetch_node(pool, nid);
}

net::awaitable<std::vector<std::byte>> share_content(db::pool& pool, store::store& storage,
                                                     std::string_view token, std::string_view nid,
                                                     const std::optional<std::string>& password) {
    const node_info node = co_await share_node(pool, token, nid, password);
    if (node.is_dir || !node.current_version_id.has_value()) {
        throw http::http_error{http::status::conflict, "No content"};
    }
    co_return co_await content_of(pool, storage, node);
}

// ---- collaboration: grants, groups, shared-with-me ----------------------------

net::awaitable<access_role> role_on_node(db::pool& pool, const auth::user& actor,
                                         const node_info& node) {
    // Soft-deleted spaces are invisible to every route, exactly like the
    // space-level gate: node ids stay resolvable during the grace window,
    // but neither the owner nor grants may keep serving them.
    auto owner = co_await pool.query("SELECT (s.owner_id = $2::uuid AND s.deleted_at IS NULL)::int "
                                     "FROM spaces s WHERE s.id = $1::uuid",
                                     {node.space_id, actor.id});
    if (owner.rows.empty()) {
        co_return access_role::none;
    }
    if (*owner.rows[0].cells[0] == "1") {
        co_return access_role::owner;
    }
    // Best grant on the node itself, any ancestor, or the whole space —
    // never on a soft-deleted space.
    auto grant = co_await pool.query(
        "WITH RECURSIVE space_ok AS ("
        "  SELECT 1 FROM spaces WHERE id = $2::uuid AND deleted_at IS NULL"
        "), chain AS ("
        "  SELECT id, parent_id FROM nodes WHERE id = $1::uuid"
        "  UNION"
        "  SELECT n.id, n.parent_id FROM nodes n JOIN chain c ON n.id = c.parent_id"
        "), hit AS ("
        "  SELECT g.role FROM grants g"
        "  WHERE EXISTS (SELECT 1 FROM space_ok)"
        "    AND ((g.node_id IS NULL AND g.space_id = $2::uuid)"
        "         OR g.node_id IN (SELECT id FROM chain))"
        "    AND ((g.principal_type = 'user' AND g.principal_id = $3::uuid)"
        "      OR (g.principal_type = 'group' AND g.principal_id IN"
        "          (SELECT group_id FROM group_members WHERE user_id = $3::uuid))))"
        "SELECT COALESCE(MAX(CASE WHEN role = 'editor' THEN 2 ELSE 1 END), 0)::text FROM hit",
        {node.id, node.space_id, actor.id});
    co_return static_cast<access_role>(std::stoi(*grant.rows[0].cells[0]));
}

net::awaitable<access_role> role_on_space(db::pool& pool, const auth::user& actor,
                                          std::string_view sid) {
    // Soft-deleted spaces are invisible to every route; restore is the one
    // owner-only path that bypasses this gate.
    auto owner = co_await pool.query("SELECT (owner_id = $2::uuid)::int FROM spaces "
                                     "WHERE id = $1::uuid AND deleted_at IS NULL",
                                     {std::string{sid}, actor.id});
    if (owner.rows.empty()) {
        co_return access_role::none;
    }
    if (*owner.rows[0].cells[0] == "1") {
        co_return access_role::owner;
    }
    auto grant = co_await pool.query(
        "SELECT COALESCE(MAX(CASE WHEN g.role = 'editor' THEN 2 ELSE 1 END), 0)::text"
        " FROM grants g"
        " WHERE g.node_id IS NULL AND g.space_id = $1::uuid"
        "   AND ((g.principal_type = 'user' AND g.principal_id = $2::uuid)"
        "     OR (g.principal_type = 'group' AND g.principal_id IN"
        "         (SELECT group_id FROM group_members WHERE user_id = $2::uuid)))",
        {std::string{sid}, actor.id});
    co_return static_cast<access_role>(std::stoi(*grant.rows[0].cells[0]));
}

namespace {

std::string kGrantSelect =
    "SELECT g.id::text, g.space_id::text, g.node_id::text, g.principal_type, "
    "g.principal_id::text, "
    "CASE WHEN g.principal_type = 'user' THEN"
    "  (SELECT CASE WHEN domain = '' THEN username ELSE username || '@' || domain END "
    "   FROM users WHERE id = g.principal_id)"
    "ELSE (SELECT name FROM groups WHERE id = g.principal_id) END, "
    "g.role, g.created_at::text FROM grants g ";

grant_info parse_grant(const db::row& row) {
    grant_info grant;
    grant.id = *row.cells[0];
    grant.space_id = *row.cells[1];
    grant.node_id = row.cells[2];
    grant.principal_type = *row.cells[3];
    grant.principal_id = *row.cells[4];
    grant.principal_name = row.cells[5].value_or("(removed)");
    grant.role = *row.cells[6];
    grant.created_at = *row.cells[7];
    return grant;
}

net::awaitable<void> require_space_owner(db::pool& pool, const auth::user& actor,
                                         const std::string& space_id) {
    auto owner = co_await pool.query(
        "SELECT 1 FROM spaces WHERE id = $1::uuid AND owner_id = $2::uuid", {space_id, actor.id});
    if (owner.rows.empty()) {
        throw http::http_error{http::status::forbidden, "Forbidden",
                               "only the space owner can manage sharing"};
    }
    co_return;
}

} // namespace

bool looks_like_uuid(std::string_view text) {
    static constexpr char kHex[] = "0123456789abcdefABCDEF";
    if (text.size() != 36)
        return false;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (text[i] != '-')
                return false;
        } else if (std::strchr(kHex, text[i]) == nullptr) {
            return false;
        }
    }
    return true;
}

// Inserts the grant row and notifies the grantee(s) — the one landing spot
// for every create_grant entry point once the target is resolved.
net::awaitable<grant_info> insert_grant(db::pool& pool, const auth::user& actor,
                                        const std::optional<std::string>& node_id,
                                        std::string_view space_id, std::string_view principal_type,
                                        std::string_view principal_id,
                                        std::string_view principal_name, std::string_view role) {
    db::result inserted;
    try {
        const std::string space{space_id}, ptype{principal_type}, pid{principal_id}, role_s{role};
        inserted = co_await pool.query(
            "INSERT INTO grants (space_id, node_id, principal_type, principal_id, role, "
            "granted_by) VALUES ($1::uuid, $2::uuid, $3, $4::uuid, $5, $6::uuid) "
            "RETURNING id::text, created_at::text",
            {space, node_id, ptype, pid, role_s, actor.id});
    } catch (const db::error& err) {
        if (err.sqlstate() == "23505") {
            throw http::http_error{http::status::conflict, "Already shared",
                                   "this principal already has a grant here"};
        }
        throw;
    }
    grant_info grant;
    grant.id = *inserted.rows[0].cells[0];
    grant.space_id = std::string{space_id};
    grant.node_id = node_id;
    grant.principal_type = std::string{principal_type};
    grant.principal_id = std::string{principal_id};
    grant.principal_name = std::string{principal_name};
    grant.role = std::string{role};
    grant.created_at = *inserted.rows[0].cells[1];
    // Notify the grantee(s): "cory shared Pictures with you".
    {
        auto space_row = co_await pool.query("SELECT name FROM spaces WHERE id = $1::uuid",
                                             {std::string{space_id}});
        const std::string space_name =
            space_row.rows.empty() ? std::string{"a space"} : *space_row.rows[0].cells[0];
        const std::string link = "#/s/" + std::string{space_id};
        if (grant.principal_type == "user") {
            co_await notify_user(pool, std::string{principal_id}, "space",
                                 actor.username + " shared " + space_name + " with you",
                                 "role: " + std::string{role}, link, grant.space_id);
        } else {
            auto members = co_await pool.query(
                "SELECT user_id::text FROM group_members WHERE group_id = $1::uuid",
                {std::string{principal_id}});
            std::vector<std::string> member_ids;
            member_ids.reserve(members.rows.size());
            for (const auto& row : members.rows) {
                member_ids.push_back(*row.cells[0]);
            }
            co_await notify_users(pool, member_ids, "space",
                                  actor.username + " shared " + space_name + " with your group",
                                  "role: " + std::string{role}, link, grant.space_id);
        }
    }
    co_return grant;
}

// Resolves the space (direct id or via a node) and checks ownership — the
// shared prologue of the grant entry points.
net::awaitable<std::string> grant_space_target(db::pool& pool, const auth::user& actor,
                                               const std::optional<std::string>& node_id,
                                               std::string_view sid) {
    std::string space_id{sid};
    if (node_id.has_value()) {
        const node_info node = co_await fetch_node(pool, *node_id);
        if (node.trashed) {
            throw http::http_error{http::status::bad_request, "Invalid target",
                                   "cannot share a trashed item"};
        }
        space_id = node.space_id;
    }
    co_await require_space_owner(pool, actor, space_id);
    co_return space_id;
}

net::awaitable<grant_info> create_grant(db::pool& pool, const auth::user& actor,
                                        const std::optional<std::string>& node_id,
                                        std::string_view sid, std::string_view principal_type,
                                        std::string_view principal, std::string_view role) {
    if (role != "viewer" && role != "editor") {
        throw http::http_error{http::status::bad_request, "Invalid role",
                               "role must be 'viewer' or 'editor'"};
    }
    const std::string space_id = co_await grant_space_target(pool, actor, node_id, sid);

    std::string principal_id;
    std::string principal_name;
    if (principal_type == "user") {
        const auto record = co_await auth::find_user_by_username(pool, principal);
        if (!record.has_value()) {
            throw http::http_error{http::status::not_found, "Unknown user",
                                   "no account with that username exists on this instance"};
        }
        if (record->u.id == actor.id) {
            throw http::http_error{http::status::bad_request, "Redundant grant",
                                   "you already own this space"};
        }
        if (co_await is_blocked(pool, record->u.id, actor.id)) {
            throw http::http_error{http::status::forbidden, "Blocked", "this user has blocked you"};
        }
        principal_id = record->u.id;
        principal_name = record->u.username;
    } else if (principal_type == "group") {
        auto group = co_await pool.query(
            "SELECT name, (owner_id = $2::uuid)::int FROM groups WHERE id = $1::uuid",
            {std::string{principal}, actor.id});
        if (group.rows.empty()) {
            throw http::http_error{http::status::not_found, "Unknown group"};
        }
        if (*group.rows[0].cells[1] != "1") {
            throw http::http_error{http::status::forbidden, "Forbidden",
                                   "you do not own that group"};
        }
        principal_id = std::string{principal};
        principal_name = *group.rows[0].cells[0];
    } else {
        throw http::http_error{http::status::bad_request, "Invalid principal",
                               "principal_type must be 'user' or 'group'"};
    }
    co_return co_await insert_grant(pool, actor, node_id, space_id, principal_type, principal_id,
                                    principal_name, role);
}

net::awaitable<grant_info> create_grant_for_user_id(db::pool& pool, const auth::user& actor,
                                                    const std::optional<std::string>& node_id,
                                                    std::string_view sid, std::string_view user_id,
                                                    std::string_view role) {
    if (role != "viewer" && role != "editor") {
        throw http::http_error{http::status::bad_request, "Invalid role",
                               "role must be 'viewer' or 'editor'"};
    }
    const std::string space_id = co_await grant_space_target(pool, actor, node_id, sid);
    if (!looks_like_uuid(user_id) || user_id == actor.id) {
        throw http::http_error{http::status::bad_request, "Redundant grant",
                               "user_id must be another user's id"};
    }
    // Locals and federation shadows alike; shadows display qualified.
    auto record = co_await pool.query(
        "SELECT CASE WHEN domain = '' THEN username::text ELSE (username || '@' || domain)::text "
        "END FROM users WHERE id = $1::uuid AND NOT disabled AND deleted_at IS NULL",
        {std::string{user_id}});
    if (record.rows.empty()) {
        throw http::http_error{http::status::not_found, "Unknown user",
                               "no account with that id exists on this instance"};
    }
    if (co_await is_blocked(pool, std::string{user_id}, actor.id)) {
        throw http::http_error{http::status::forbidden, "Blocked", "this user has blocked you"};
    }
    co_return co_await insert_grant(pool, actor, node_id, space_id, "user", std::string{user_id},
                                    *record.rows[0].cells[0], role);
}

net::awaitable<std::vector<grant_info>> list_node_grants(db::pool& pool, const auth::user& actor,
                                                         std::string_view nid) {
    const node_info node = co_await fetch_node(pool, nid);
    co_await require_space_owner(pool, actor, node.space_id);
    auto rows = co_await pool.query(
        std::string{kGrantSelect} + "WHERE g.node_id = $1::uuid ORDER BY g.created_at", {node.id});
    std::vector<grant_info> out;
    for (const auto& row : rows.rows) {
        out.push_back(parse_grant(row));
    }
    co_return out;
}

net::awaitable<std::vector<grant_info>> list_space_grants(db::pool& pool, const auth::user& actor,
                                                          std::string_view sid) {
    co_await require_space_owner(pool, actor, std::string{sid});
    auto rows = co_await pool.query(std::string{kGrantSelect} +
                                        "WHERE g.node_id IS NULL AND g.space_id = $1::uuid "
                                        "ORDER BY g.created_at",
                                    {std::string{sid}});
    std::vector<grant_info> out;
    for (const auto& row : rows.rows) {
        out.push_back(parse_grant(row));
    }
    co_return out;
}

net::awaitable<void> revoke_grant(db::pool& pool, const auth::user& actor, std::string_view id) {
    auto rows = co_await pool.query(
        "SELECT space_id::text, principal_type, principal_id::text FROM grants WHERE id = $1::uuid",
        {std::string{id}});
    if (rows.rows.empty()) {
        throw http::http_error{http::status::not_found, "Grant not found"};
    }
    const std::string space_id = *rows.rows[0].cells[0];
    const std::string ptype = *rows.rows[0].cells[1];
    const std::string pid = *rows.rows[0].cells[2];

    // Space owner revokes any grant; a direct grantee can remove themselves.
    // Group shares are left by removing yourself from the group.
    if ((co_await role_on_space(pool, actor, space_id)) >= access_role::owner ||
        (ptype == "user" && pid == actor.id)) {
        co_await pool.query("DELETE FROM grants WHERE id = $1::uuid", {std::string{id}});
        co_return;
    }
    throw http::http_error{http::status::forbidden, "Forbidden", "not your grant"};
}

net::awaitable<std::vector<shared_entry>> shared_with_me(db::pool& pool, const auth::user& actor) {
    auto rows = co_await pool.query(
        "SELECT s.id::text, s.name, g.node_id::text, COALESCE(n.name, ''), "
        "COALESCE(n.is_dir::int, 1)::int, COALESCE((SELECT size FROM versions WHERE id = "
        "n.current_version_id), 0)::text, g.role, u.username, s.kind, g.id::text, gr.name, "
        "EXISTS (SELECT 1 FROM space_notify n2 WHERE n2.user_id = $1::uuid "
        "AND n2.space_id = s.id)::int::text "
        "FROM grants g "
        "JOIN spaces s ON s.id = g.space_id "
        "JOIN users u ON u.id = s.owner_id "
        "LEFT JOIN nodes n ON n.id = g.node_id AND n.deleted_at IS NULL "
        "LEFT JOIN groups gr ON g.principal_type = 'group' AND gr.id = g.principal_id "
        "WHERE s.deleted_at IS NULL AND ("
        "  (g.principal_type = 'user' AND g.principal_id = $1::uuid)"
        "  OR (g.principal_type = 'group' AND g.principal_id IN"
        "      (SELECT group_id FROM group_members WHERE user_id = $1::uuid))"
        ") ORDER BY gr.name NULLS FIRST, s.name, 4",
        {actor.id});
    std::vector<shared_entry> out;
    for (const auto& row : rows.rows) {
        shared_entry entry;
        entry.space_id = *row.cells[0];
        entry.space_name = *row.cells[1];
        entry.node_id = row.cells[2];
        entry.node_name = *row.cells[3];
        entry.is_dir = *row.cells[4] == "1";
        entry.size = std::stoll(*row.cells[5]);
        entry.role = *row.cells[6];
        entry.owner_username = *row.cells[7];
        entry.space_kind = row.cells.size() > 8 ? row.cells[8].value_or("files") : "files";
        entry.grant_id = row.cells.size() > 9 ? row.cells[9].value_or("") : "";
        entry.group_name = row.cells.size() > 10 ? row.cells[10] : std::nullopt;
        entry.notify = row.cells.size() > 11 && *row.cells[11] == "1";
        out.push_back(entry);
    }
    co_return out;
}

net::awaitable<group_info> create_group(db::pool& pool, const auth::user& actor,
                                        std::string_view name) {
    validate_name(name);
    auto rows = co_await pool.query("INSERT INTO groups (owner_id, name) VALUES ($1::uuid, $2) "
                                    "RETURNING id::text, name, created_at::text",
                                    {actor.id, std::string{name}});
    group_info group;
    group.id = *rows.rows[0].cells[0];
    group.name = *rows.rows[0].cells[1];
    group.owned = true;
    group.members = 0;
    group.created_at = *rows.rows[0].cells[2];
    co_return group;
}

net::awaitable<std::vector<group_info>> list_groups(db::pool& pool, const auth::user& actor) {
    auto rows = co_await pool.query(
        "SELECT g.id::text, g.name, (g.owner_id = $1::uuid)::int, "
        "(SELECT count(*) FROM group_members m WHERE m.group_id = g.id)::text, "
        "CASE WHEN ou.domain = '' THEN ou.username::text ELSE "
        "(ou.username || '@' || ou.domain)::text END AS owner_name, "
        "g.created_at::text FROM groups g JOIN users ou ON ou.id = g.owner_id "
        "WHERE g.owner_id = $1::uuid OR EXISTS "
        "(SELECT 1 FROM group_members m WHERE m.group_id = g.id AND m.user_id = $1::uuid) "
        "ORDER BY g.name",
        {actor.id});
    std::vector<group_info> out;
    for (const auto& row : rows.rows) {
        out.push_back(group_info{.id = *row.cells[0],
                                 .name = *row.cells[1],
                                 .owned = *row.cells[2] == "1",
                                 .members = std::stoll(*row.cells[3]),
                                 .owner_name = *row.cells[4],
                                 .created_at = *row.cells[5]});
    }
    co_return out;
}

namespace {

net::awaitable<void> require_group_access(db::pool& pool, const auth::user& actor,
                                          std::string_view gid, bool owner_only) {
    auto rows = co_await pool.query(
        "SELECT (owner_id = $2::uuid)::int, "
        "EXISTS (SELECT 1 FROM group_members m WHERE m.group_id = g.id AND m.user_id = "
        "$2::uuid)::int FROM groups g WHERE g.id = $1::uuid",
        {std::string{gid}, actor.id});
    if (rows.rows.empty()) {
        throw http::http_error{http::status::not_found, "Group not found"};
    }
    if (*rows.rows[0].cells[0] == "1") {
        co_return;
    }
    if (!owner_only && *rows.rows[0].cells[1] == "1") {
        co_return;
    }
    throw http::http_error{http::status::forbidden, "Forbidden", "not your group"};
}

} // namespace

net::awaitable<void> delete_group(db::pool& pool, const auth::user& actor, std::string_view gid) {
    co_await require_group_access(pool, actor, gid, true);
    // Grants have no FK to groups (polymorphic principal): drop them with the
    // group or they linger as zombies the sharing view still renders. One
    // transaction so a failure can't leave a live group without its grants.
    co_await pool.with_transaction([&](db::session& tx) -> net::awaitable<void> {
        co_await tx.query(
            "DELETE FROM grants WHERE principal_type = 'group' AND principal_id = $1::uuid",
            {std::string{gid}});
        co_await tx.query("DELETE FROM groups WHERE id = $1::uuid", {std::string{gid}});
        co_return;
    });
    co_return;
}

net::awaitable<std::vector<group_member_info>>
list_group_members(db::pool& pool, const auth::user& actor, std::string_view gid) {
    co_await require_group_access(pool, actor, gid, false);
    // The owner is displayed next to the group name, not as a member row.
    auto rows = co_await pool.query(
        "SELECT m.user_id::text, u.username, m.added_at::text, u.domain::text "
        "FROM group_members m JOIN users u ON u.id = m.user_id JOIN groups g ON "
        "g.id = m.group_id WHERE m.group_id = $1::uuid AND m.user_id <> g.owner_id "
        "ORDER BY u.username",
        {std::string{gid}});
    std::vector<group_member_info> out;
    for (const auto& row : rows.rows) {
        const std::string domain = row.cells[3].has_value() ? *row.cells[3] : "";
        out.push_back(group_member_info{
            .user_id = *row.cells[0],
            .username = domain.empty() ? *row.cells[1]
                                       : *row.cells[1] + "@" + domain, // shadows display qualified
            .added_at = *row.cells[2]});
    }
    co_return out;
}

// ---- ownership transfer -------------------------------------------------------
//
// Groups: direct handover (no accounting attached). Spaces: two-phase —
// storage billing follows spaces.owner_id, so the recipient must accept
// before the byte accounting moves onto their quota.

net::awaitable<void> audit_event(db::pool& pool, const auth::user& actor, std::string_view action,
                                 std::string_view target, const std::string& detail_json) {
    co_await pool.query(
        "INSERT INTO audit_log (actor_id, actor, action, target, detail) "
        "VALUES ($1::uuid, $2, $3, $4, $5::jsonb)",
        params_of(actor.id, actor.username, std::string{action}, std::string{target}, detail_json));
}

net::awaitable<void> transfer_group(db::pool& pool, const auth::user& actor, std::string_view gid,
                                    std::string_view to_user_id) {
    auto group = co_await pool.query("SELECT owner_id::text, name FROM groups WHERE id = $1::uuid",
                                     {std::string{gid}});
    if (group.rows.empty()) {
        throw http::http_error{http::status::not_found, "Group not found"};
    }
    if (*group.rows[0].cells[0] != actor.id) {
        throw http::http_error{http::status::forbidden, "Forbidden", "only the owner can transfer"};
    }
    if (!looks_like_uuid(to_user_id) || to_user_id == actor.id) {
        throw http::http_error{http::status::bad_request, "Invalid recipient",
                               "user_id must be another user's id"};
    }
    auto target = co_await pool.query(
        "SELECT u.username FROM group_members m JOIN users u ON u.id = m.user_id "
        "WHERE m.group_id = $1::uuid AND m.user_id = $2::uuid "
        "AND NOT u.disabled AND u.deleted_at IS NULL",
        params_of(std::string{gid}, std::string{to_user_id}));
    if (target.rows.empty()) {
        throw http::http_error{http::status::bad_request, "Invalid recipient",
                               "ownership passes to current members only"};
    }
    const std::string name{*group.rows[0].cells[1]};
    co_await pool.query("UPDATE groups SET owner_id = $1::uuid WHERE id = $2::uuid",
                        params_of(std::string{to_user_id}, std::string{gid}));
    // Ownership was implicit access: keep the old owner in the group as a
    // plain member — leaving is their own separate action.
    co_await pool.query("INSERT INTO group_members (group_id, user_id) VALUES ($1::uuid, $2::uuid) "
                        "ON CONFLICT DO NOTHING",
                        params_of(std::string{gid}, actor.id));
    co_await audit_event(pool, actor, "group.transferred", name,
                         json::serialize(json::object{{"to", *target.rows[0].cells[0]}}));
    co_await notify_users(pool, {std::string{to_user_id}}, "transfer",
                          "You now own the group " + name, "", "#/sharing", std::string{gid});
}

net::awaitable<void> offer_space_ownership(db::pool& pool, const auth::user& actor,
                                           std::string_view sid, std::string_view to_user_id) {
    auto space = co_await pool.query("SELECT owner_id::text, name FROM spaces WHERE id = $1::uuid "
                                     "AND deleted_at IS NULL",
                                     {std::string{sid}});
    if (space.rows.empty()) {
        throw http::http_error{http::status::not_found, "Space not found"};
    }
    if (*space.rows[0].cells[0] != actor.id) {
        throw http::http_error{http::status::forbidden, "Forbidden", "only the owner can transfer"};
    }
    if (!looks_like_uuid(to_user_id) || to_user_id == actor.id) {
        throw http::http_error{http::status::bad_request, "Invalid recipient",
                               "user_id must be another user's id"};
    }
    // The recipient must already see the space, and be alive.
    if ((co_await role_on_space(pool, auth::user{.id = std::string{to_user_id}, .username = ""},
                                sid)) < access_role::viewer) {
        throw http::http_error{http::status::bad_request, "Invalid recipient",
                               "ownership passes to people who already have access"};
    }
    auto alive = co_await pool.query(
        "SELECT 1 FROM users WHERE id = $1::uuid AND NOT disabled AND deleted_at IS NULL",
        {std::string{to_user_id}});
    if (alive.rows.empty()) {
        throw http::http_error{http::status::bad_request, "Invalid recipient", "no such user"};
    }
    const std::string name{*space.rows[0].cells[1]};
    co_await pool.query(
        "INSERT INTO space_transfer_offers (space_id, from_id, to_id) VALUES ($1::uuid, $2::uuid, "
        "$3::uuid) ON CONFLICT (space_id) DO UPDATE SET from_id = $2::uuid, to_id = $3::uuid, "
        "created_at = now()",
        params_of(std::string{sid}, actor.id, std::string{to_user_id}));
    co_await audit_event(pool, actor, "space.transfer_offered", name,
                         json::serialize(json::object{{"to", std::string{to_user_id}}}));
    co_await notify_users(pool, {std::string{to_user_id}}, "transfer",
                          actor.username + " offers you ownership of " + name, "", "#/sharing",
                          std::string{sid});
}

net::awaitable<void> accept_space_ownership(db::pool& pool, const auth::user& actor,
                                            std::string_view sid) {
    co_await pool.with_transaction([&](db::session& tx) -> net::awaitable<void> {
        // Claim the offer atomically: DELETE ... RETURNING is the CAS. Two
        // concurrent accepts used to both pass the existence check and bill
        // the transfer twice (free quota for the offeror).
        auto offer = co_await tx.query(
            "DELETE FROM space_transfer_offers WHERE space_id = $1::uuid AND to_id = $2::uuid "
            "RETURNING from_id::text",
            params_of(std::string{sid}, actor.id));
        if (offer.rows.empty()) {
            throw http::http_error{http::status::not_found, "No pending offer"};
        }
        const std::string from_id{*offer.rows[0].cells[0]};
        // The bill moves: recompute the space's live usage once, in-transaction,
        // rather than trusting anything recorded at offer time.
        auto usage = co_await tx.query(
            "SELECT COALESCE(SUM(v.size), 0)::text FROM nodes n JOIN versions v ON "
            "v.id = n.current_version_id WHERE n.space_id = $1::uuid AND n.deleted_at IS NULL",
            params_of(std::string{sid}));
        const std::string bytes{*usage.rows[0].cells[0]};
        co_await tx.query("UPDATE spaces SET owner_id = $1::uuid WHERE id = $2::uuid",
                          params_of(actor.id, std::string{sid}));
        co_await tx.query("UPDATE users SET used_bytes = used_bytes + $1 WHERE id = $2::uuid",
                          params_of(bytes, actor.id));
        co_await tx.query("UPDATE users SET used_bytes = used_bytes - $1 WHERE id = $2::uuid",
                          params_of(bytes, from_id));
        // The new owner holds the space outright: their direct share row is
        // redundant and disappears (group-based access stays — it covers the
        // other members too). The old owner keeps editor access; the new
        // owner can revoke it like any editor grant.
        co_await tx.query("DELETE FROM grants WHERE space_id = $1::uuid AND node_id IS NULL AND "
                          "principal_type = 'user' AND principal_id = $2::uuid",
                          params_of(std::string{sid}, actor.id));
        co_await tx.query(
            "INSERT INTO grants (space_id, principal_type, principal_id, role, granted_by) "
            "SELECT $1::uuid, 'user', $2::uuid, 'editor', $3::uuid WHERE NOT EXISTS "
            "(SELECT 1 FROM grants WHERE space_id = $1::uuid AND node_id IS NULL AND "
            "principal_type = 'user' AND principal_id = $2::uuid)",
            params_of(std::string{sid}, from_id, actor.id));
        co_await tx.query("DELETE FROM notifications WHERE user_id = $1::uuid AND subject_id = $2",
                          params_of(actor.id, std::string{sid}));
    });
    const auto offer = co_await pool.query("SELECT s.name FROM spaces s WHERE s.id = $1::uuid",
                                           params_of(std::string{sid}));
    const std::string name = offer.rows.empty() ? "" : std::string{*offer.rows[0].cells[0]};
    // from_id for the audit trail: re-read from the grant the accept created.
    const auto grant = co_await pool.query(
        "SELECT principal_id::text FROM grants WHERE space_id = $1::uuid AND node_id IS NULL "
        "AND principal_type = 'user' AND role = 'editor'",
        params_of(std::string{sid}));
    const std::string from_id = grant.rows.empty() ? "" : std::string{*grant.rows[0].cells[0]};
    co_await audit_event(pool, actor, "space.transferred", name,
                         json::serialize(json::object{{"from", from_id}}));
    co_await notify_users(pool, {from_id}, "transfer",
                          "Ownership of " + name + " transferred to " + actor.username +
                              " — you keep editor access",
                          "", "#/sharing", std::string{sid});
}

net::awaitable<void> decline_space_ownership(db::pool& pool, const auth::user& actor,
                                             std::string_view sid) {
    auto offer = co_await pool.query(
        "DELETE FROM space_transfer_offers WHERE space_id = $1::uuid AND to_id = $2::uuid "
        "RETURNING from_id::text",
        params_of(std::string{sid}, actor.id));
    if (offer.rows.empty()) {
        throw http::http_error{http::status::not_found, "No pending offer"};
    }
    auto name_rows =
        co_await pool.query("SELECT name FROM spaces WHERE id = $1::uuid", {std::string{sid}});
    const std::string name =
        name_rows.rows.empty() ? "a space" : std::string{*name_rows.rows[0].cells[0]};
    co_await pool.query("DELETE FROM notifications WHERE user_id = $1::uuid AND subject_id = $2",
                        params_of(actor.id, std::string{sid}));
    co_await notify_users(pool, {std::string{*offer.rows[0].cells[0]}}, "transfer",
                          actor.username + " declined ownership of " + name, "", "#/sharing",
                          std::string{sid});
}

net::awaitable<void> cancel_space_ownership(db::pool& pool, const auth::user& actor,
                                            std::string_view sid) {
    auto rows = co_await pool.query(
        "DELETE FROM space_transfer_offers o USING spaces s WHERE o.space_id = s.id AND "
        "o.space_id = $1::uuid AND s.owner_id = $2::uuid RETURNING 1",
        params_of(std::string{sid}, actor.id));
    if (rows.rows.empty()) {
        throw http::http_error{http::status::not_found, "No pending offer"};
    }
    co_await pool.query("DELETE FROM notifications WHERE kind = 'transfer' AND subject_id = $1",
                        params_of(std::string{sid}));
}

net::awaitable<space_transfers> list_space_transfers(db::pool& pool, const auth::user& actor) {
    space_transfers out;
    auto incoming = co_await pool.query(
        "SELECT o.space_id::text, s.name, u.username, o.created_at::text "
        "FROM space_transfer_offers o JOIN spaces s ON s.id = o.space_id "
        "JOIN users u ON u.id = o.from_id WHERE o.to_id = $1::uuid ORDER BY o.created_at",
        {actor.id});
    for (const auto& row : incoming.rows) {
        out.incoming.push_back(space_transfer_in{.space_id = *row.cells[0],
                                                 .space_name = *row.cells[1],
                                                 .from_username = *row.cells[2],
                                                 .created_at = *row.cells[3]});
    }
    auto outgoing = co_await pool.query(
        "SELECT o.space_id::text, s.name, u.username, o.created_at::text "
        "FROM space_transfer_offers o JOIN spaces s ON s.id = o.space_id "
        "JOIN users u ON u.id = o.to_id WHERE o.from_id = $1::uuid ORDER BY o.created_at",
        {actor.id});
    for (const auto& row : outgoing.rows) {
        out.outgoing.push_back(space_transfer_out{.space_id = *row.cells[0],
                                                  .space_name = *row.cells[1],
                                                  .to_username = *row.cells[2],
                                                  .created_at = *row.cells[3]});
    }
    co_return out;
}

net::awaitable<std::int64_t>
prune_federation_shadows(db::pool& pool, const std::vector<std::string>& keep_domains) {
    // Bind the kept domains as a text array ('' = local is always kept).
    std::string kept = "{";
    for (std::size_t i = 0; i < keep_domains.size(); ++i) {
        if (i > 0) {
            kept += ',';
        }
        kept += keep_domains[i];
    }
    kept += "}";
    const std::string params_kept = kept;

    auto count = co_await pool.query(
        "SELECT count(*) FROM users WHERE domain <> '' AND NOT (domain = ANY($1::text[]))",
        {params_kept});
    const std::int64_t pruned = std::stoll(*count.rows[0].cells[0]);
    if (pruned == 0) {
        co_return 0;
    }
    // Grants are polymorphic (no FK to users): drop the ones pointing at
    // shadows before the users go, or they linger as zombies.
    co_await pool.query("DELETE FROM grants g WHERE g.principal_type = 'user' AND EXISTS "
                        "(SELECT 1 FROM users u WHERE u.id = g.principal_id AND u.domain <> '' AND "
                        "NOT (u.domain = ANY($1::text[])))",
                        {params_kept});
    // Mirror conversations homed on removed friends are dead replicas.
    co_await pool.query("DELETE FROM conversations WHERE origin_domain <> '' AND "
                        "NOT (origin_domain = ANY($1::text[]))",
                        {params_kept});
    // Users last: their membership, wrapped keys and notifications cascade.
    co_await pool.query("DELETE FROM users WHERE domain <> '' AND NOT (domain = ANY($1::text[]))",
                        {params_kept});
    co_return pruned;
}

net::awaitable<group_member_info> add_group_member(db::pool& pool, const auth::user& actor,
                                                   std::string_view gid,
                                                   std::string_view username) {
    const auto record = co_await auth::find_user_by_username(pool, username);
    if (!record.has_value()) {
        throw http::http_error{http::status::not_found, "Unknown user",
                               "no account with that username exists on this instance"};
    }
    co_return co_await add_group_member_by_id(pool, actor, gid, record->u.id);
}

// Accepts local users and federation shadows alike (any users row). Returns
// the display name qualified for federated members.
net::awaitable<group_member_info> add_group_member_by_id(db::pool& pool, const auth::user& actor,
                                                         std::string_view gid,
                                                         std::string_view user_id) {
    co_await require_group_access(pool, actor, gid, true);
    auto record = co_await pool.query(
        "SELECT username::text, domain::text, CASE WHEN domain = '' THEN username::text ELSE "
        "(username || '@' || domain)::text END AS shown FROM users WHERE id = $1::uuid "
        "AND NOT disabled AND deleted_at IS NULL",
        {std::string{user_id}});
    if (record.rows.empty()) {
        throw http::http_error{http::status::not_found, "Unknown user",
                               "no account with that id exists on this instance"};
    }
    // Adding to a group grants space access: respect the invitee's blocks.
    if (co_await is_blocked(pool, user_id, actor.id)) {
        throw http::http_error{http::status::forbidden, "Blocked", "this user has blocked you"};
    }
    std::string added_at;
    try {
        auto inserted = co_await pool.query(
            "INSERT INTO group_members (group_id, user_id) VALUES ($1::uuid, $2::uuid) "
            "RETURNING added_at::text",
            {std::string{gid}, std::string{user_id}});
        added_at = *inserted.rows[0].cells[0];
    } catch (const db::error& err) {
        if (err.sqlstate() == "23505") {
            throw http::http_error{http::status::conflict, "Already a member"};
        }
        throw;
    }
    co_return group_member_info{.user_id = std::string{user_id},
                                .username = *record.rows[0].cells[2],
                                .added_at = added_at};
}

net::awaitable<void> remove_group_member(db::pool& pool, const auth::user& actor,
                                         std::string_view gid, std::string_view uid) {
    // The owner removes anyone; members may remove themselves (leave).
    if (actor.id != uid) {
        co_await require_group_access(pool, actor, gid, true);
    } else {
        co_await require_group_access(pool, actor, gid, false);
    }
    co_await pool.query(
        "DELETE FROM group_members WHERE group_id = $1::uuid AND user_id = $2::uuid",
        {std::string{gid}, std::string{uid}});
    co_return;
}

namespace {

int hex_nibble(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return 10 + (c - 'a');
    }
    if (c >= 'A' && c <= 'F') {
        return 10 + (c - 'A');
    }
    return -1;
}

} // namespace

net::awaitable<std::optional<std::vector<std::byte>>>
cached_thumbnail(db::pool& pool, std::string_view version_id, int size) {
    auto rows = co_await pool.query(
        "SELECT encode(content, 'hex') FROM photo_thumbnails WHERE version_id = $1::uuid AND "
        "size = $2",
        {std::string{version_id}, std::to_string(size)});
    if (rows.rows.empty() || !rows.rows[0].cells[0].has_value()) {
        co_return std::nullopt;
    }
    const std::string& hex = *rows.rows[0].cells[0];
    if (hex.size() % 2 != 0) {
        co_return std::nullopt;
    }
    std::vector<std::byte> out;
    out.reserve(hex.size() / 2);
    for (std::size_t i = 0; i < hex.size(); i += 2) {
        const int hi = hex_nibble(hex[i]);
        const int lo = hex_nibble(hex[i + 1]);
        if (hi < 0 || lo < 0) {
            co_return std::nullopt;
        }
        out.push_back(static_cast<std::byte>((hi << 4) | lo));
    }
    co_return out;
}

net::awaitable<void> store_thumbnail(db::pool& pool, std::string_view version_id, int size,
                                     std::span<const std::byte> jpeg) {
    // JPEG bytes are not valid UTF-8 text: ship them as a hex literal and
    // let postgres decode into bytea.
    static const char* kDigits = "0123456789abcdef";
    std::string hex;
    hex.reserve(jpeg.size() * 2);
    for (const auto byte : jpeg) {
        const auto value = static_cast<unsigned char>(byte);
        hex.push_back(kDigits[value >> 4]);
        hex.push_back(kDigits[value & 0xF]);
    }
    co_await pool.query("INSERT INTO photo_thumbnails (version_id, size, content) "
                        "VALUES ($1::uuid, $2, decode($3, 'hex')) "
                        "ON CONFLICT (version_id, size) DO NOTHING",
                        {std::string{version_id}, std::to_string(size), hex});
    co_return;
}

net::awaitable<std::vector<node_info>> search_nodes(db::pool& pool, const auth::user& actor,
                                                    std::string_view sid, std::string_view query) {
    if (query.size() < 2) {
        co_return std::vector<node_info>{};
    }
    // Shared spaces search exactly like they list: viewer grant suffices —
    // the old owner-only gate made every shared space unsearchable.
    const access_role role = co_await role_on_space(pool, actor, sid);
    if (role < access_role::viewer) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    auto rows = co_await pool.query(
        std::string{kNodeSelect} +
            "WHERE n.space_id = $1::uuid AND n.deleted_at IS NULL AND "
            "(similarity(lower(n.name), lower($2)) > 0.15 OR n.name ILIKE '%' || $2 || '%') "
            "ORDER BY similarity(lower(n.name), lower($2)) DESC LIMIT 50",
        {std::string{sid}, std::string{query}});
    std::vector<node_info> out;
    for (const auto& row : rows.rows) {
        out.push_back(parse_node(row));
    }
    co_return out;
}

net::awaitable<std::vector<search_hit>> search_all_nodes(db::pool& pool, const auth::user& actor,
                                                         std::string_view query) {
    if (query.size() < 2) {
        co_return std::vector<search_hit>{};
    }
    // Same visibility rule as list_spaces: owned spaces plus space-level
    // grants (direct or via group membership); node-scoped grants do not
    // widen a search, matching the listing routes. Column list mirrors
    // kNodeSelect (parse_node reads the first nine cells) plus the space
    // name kNodeSelect's FROM clause cannot carry.
    auto rows = co_await pool.query(
        "SELECT n.id::text, n.space_id::text, n.parent_id::text, n.name, n.is_dir::int, "
        "n.current_version_id::text, COALESCE((SELECT size FROM versions WHERE id = "
        "n.current_version_id), 0)::text, (n.deleted_at IS NOT NULL)::int, n.created_at::text, "
        "s.name, s.kind FROM nodes n JOIN spaces s ON s.id = n.space_id "
        "WHERE n.deleted_at IS NULL AND s.deleted_at IS NULL AND "
        "(s.owner_id = $1::uuid OR EXISTS (SELECT 1 FROM grants g "
        "WHERE g.node_id IS NULL AND g.space_id = s.id AND "
        "((g.principal_type = 'user' AND g.principal_id = $1::uuid) OR "
        "(g.principal_type = 'group' AND g.principal_id IN (SELECT group_id FROM "
        "group_members WHERE user_id = $1::uuid))))) AND "
        "(similarity(lower(n.name), lower($2)) > 0.15 OR n.name ILIKE '%' || $2 || '%') "
        "ORDER BY similarity(lower(n.name), lower($2)) DESC LIMIT 50",
        {actor.id, std::string{query}});
    std::vector<search_hit> out;
    for (const auto& row : rows.rows) {
        // kNodeSelect's nine columns come first; the joined space columns last.
        out.push_back(search_hit{parse_node(row), row.cells[9].has_value() ? *row.cells[9] : "",
                                 row.cells[10].has_value() ? *row.cells[10] : ""});
    }
    co_return out;
}

// ---- native space kinds -------------------------------------------------------

bool known_space_kind(std::string_view kind) {
    return kind == "files" || kind == "gallery" || kind == "board" || kind == "calendar" ||
           kind == "recipe" || kind == "office";
}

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
    const bool space_owner = role >= access_role::owner || actor.role == "admin";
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
    const bool owner_here =
        (co_await role_on_space(pool, actor, sid)) >= access_role::owner || actor.role == "admin";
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
    const bool owner_here =
        (co_await role_on_space(pool, actor, sid)) >= access_role::owner || actor.role == "admin";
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
    if (role < access_role::owner && actor.role != "admin") {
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
    const bool space_owner =
        (co_await role_on_space(pool, actor, sid)) >= access_role::owner || actor.role == "admin";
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
    if (role < access_role::owner && actor.role != "admin") {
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
    const bool space_owner = role >= access_role::owner || actor.role == "admin";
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
    if (role < access_role::owner && actor.role != "admin") {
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
    if (role < access_role::owner && actor.role != "admin") {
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
    if (role < access_role::owner && actor.role != "admin") {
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
    if (role < access_role::owner && actor.role != "admin") {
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

// ---- calendar spaces -----------------------------------------------------------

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
    const bool can_delete_any = role >= access_role::owner || actor.role == "admin";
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
    const bool can_delete_any = role >= access_role::owner || actor.role == "admin";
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
    auto rows = co_await pool.query(
        "SELECT node_id::text, taken_at, lat::text, lon::text, make, model, width::text, "
        "height::text FROM photo_meta WHERE space_id = $1::uuid AND node_id = ANY($2::uuid[])",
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
        out.emplace(c[0].value_or(""), std::move(meta));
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

// ---- private messages, blocks, notifications ------------------------------------

net::awaitable<bool> is_blocked(db::pool& pool, std::string_view a, std::string_view b) {
    auto rows = co_await pool.query(
        "SELECT 1 FROM user_blocks WHERE (blocker = $1::uuid AND blocked = $2::uuid) "
        "OR (blocker = $2::uuid AND blocked = $1::uuid)",
        params_of(std::string{a}, std::string{b}));
    co_return !rows.rows.empty();
}

std::string presence_sql(const std::string& user_expr) {
    // An explicit client report (POST /api/v1/presence — app activity) wins
    // over the session ladder while fresh: sync traffic stamps last_used_at
    // every few seconds, which must not override an away report.
    return "COALESCE("
           "(SELECT CASE WHEN pu.presence_status = 'online' "
           "AND pu.presence_at >= now() - interval '2 minutes' THEN 'online' "
           "WHEN pu.presence_status = 'away' "
           "AND pu.presence_at >= now() - interval '30 minutes' THEN 'away' END "
           "FROM users pu WHERE pu.id = " +
           user_expr +
           "), "
           "COALESCE((SELECT CASE WHEN MAX(s.last_used_at) >= now() - interval '2 minutes' "
           "THEN 'online' WHEN MAX(s.last_used_at) >= now() - interval '30 minutes' "
           "THEN 'away' ELSE '' END FROM sessions s WHERE s.user_id = " +
           user_expr + " AND s.expires_at > now() AND s.last_used_at IS NOT NULL), ''))";
}

net::awaitable<std::vector<conversation_summary>>
list_conversations(db::pool& pool, const auth::user& actor,
                   const std::optional<std::string>& only_id) {
    auto rows = co_await pool.query(
        "SELECT c.id::text, c.kind, c.title, "
        // Message bodies are opaque ciphertext now; the list shows no preview.
        "COALESCE((SELECT '' FROM messages m WHERE m.conversation_id = c.id "
        "          ORDER BY created_at DESC LIMIT 1), ''), "
        "COALESCE((SELECT created_at::text FROM messages m WHERE m.conversation_id = c.id "
        "          ORDER BY created_at DESC LIMIT 1), ''), "
        "(SELECT count(*) FROM messages m WHERE m.conversation_id = c.id "
        " AND m.sender_id <> $1::uuid "
        " AND m.created_at > COALESCE(cm.last_read_at, to_timestamp(0)))::text "
        "FROM conversations c "
        "JOIN conversation_members cm ON cm.conversation_id = c.id AND cm.user_id = $1::uuid "
        "AND ($2::uuid IS NULL OR c.id = $2::uuid) "
        "ORDER BY (SELECT created_at FROM messages WHERE conversation_id = c.id "
        "          ORDER BY created_at DESC LIMIT 1) DESC NULLS LAST",
        params_of(actor.id, only_id));
    std::vector<std::string> ids;
    for (const auto& row : rows.rows) {
        ids.push_back(*row.cells[0]);
    }
    std::map<std::string, std::vector<conversation_member_summary>> members;
    if (!ids.empty()) {
        std::string list = "{";
        for (std::size_t i = 0; i < ids.size(); i++) {
            list += (i > 0 ? "," : "") + ids[i];
        }
        list += "}";
        // Display names: federation shadows render as user@domain.
        auto member_rows = co_await pool.query(
            "SELECT cm.conversation_id::text, u.id::text, "
            "CASE WHEN u.domain = '' THEN u.username::text ELSE "
            "(u.username || '@' || u.domain)::text END AS shown, "
            "COALESCE(cm.last_read_at::text, ''), " +
                presence_sql("u.id") +
                " FROM conversation_members cm JOIN users u ON u.id = cm.user_id "
                "WHERE cm.conversation_id = ANY($1::uuid[]) ORDER BY shown",
            params_of(list));
        for (const auto& row : member_rows.rows) {
            members[*row.cells[0]].push_back(conversation_member_summary{
                .user_id = *row.cells[1],
                .username = *row.cells[2],
                .read_at = *row.cells[3],
                .presence = row.cells[4].value_or(""),
            });
        }
    }
    std::vector<conversation_summary> out;
    for (const auto& row : rows.rows) {
        conversation_summary convo;
        convo.id = *row.cells[0];
        convo.kind = *row.cells[1];
        convo.title = *row.cells[2];
        convo.last_body = *row.cells[3];
        convo.last_at = *row.cells[4];
        convo.unread = std::stoll(*row.cells[5]);
        convo.members = members[convo.id];
        out.push_back(std::move(convo));
    }
    co_return out;
}

// ---- chat federation fan-out --------------------------------------------------
//
// A conversation is either a HOME (origin_domain = '') or a MIRROR of one on
// the friend (origin_domain = the home's domain). Local events on either side
// append outbox rows for the friend; the poll loop delivers them. Principals
// travel canonically as username@domain so the receiver resolves (or creates)
// the right row: a domain equal to the receiver's own means its local user.

struct fed_convo {
    std::string origin_uuid; // the HOME's conversation id
    std::string home_domain; // '' when this server is the home
    std::string local_id;
};

net::awaitable<std::optional<fed_convo>> fed_lookup(db::pool& pool, std::string_view cid) {
    auto rows =
        co_await pool.query("SELECT id::text, COALESCE(origin_uuid::text, id::text), origin_domain "
                            "FROM conversations WHERE id = $1::uuid",
                            params_of(std::string{cid}));
    if (rows.rows.empty()) {
        co_return std::nullopt;
    }
    co_return fed_convo{.origin_uuid = *rows.rows[0].cells[1],
                        .home_domain = *rows.rows[0].cells[2],
                        .local_id = *rows.rows[0].cells[0]};
}

// Canonical wire principal for a member row (username, domain).
std::string fed_principal(std::string_view username, std::string_view domain,
                          std::string_view my_domain) {
    return std::string{username} + "@" +
           (domain.empty() ? std::string{my_domain} : std::string{domain});
}

// Distinct remote destinations for a conversation: the home's domain when we
// mirror, otherwise the domains of remote members.
net::awaitable<std::vector<std::string>> fed_destinations(db::pool& pool, const fed_convo& convo,
                                                          std::string_view my_domain) {
    std::vector<std::string> out;
    if (!convo.home_domain.empty()) {
        out.push_back(convo.home_domain);
        co_return out;
    }
    auto rows = co_await pool.query(
        "SELECT DISTINCT u.domain FROM conversation_members m JOIN users u ON u.id = m.user_id "
        "WHERE m.conversation_id = $1::uuid AND u.domain <> ''",
        params_of(convo.local_id));
    for (const auto& row : rows.rows) {
        out.push_back(*row.cells[0]);
    }
    (void)my_domain;
    co_return out;
}

net::awaitable<conversation_summary> create_conversation(db::pool& pool, const auth::user& actor,
                                                         const std::vector<std::string>& member_ids,
                                                         std::string_view title, bool* existing,
                                                         std::string_view my_domain) {
    // No chat key, no conversation: without an identity a member could never
    // be wrapped for, so the create is refused up front.
    {
        std::string ids = "{" + actor.id;
        for (const auto& member : member_ids) {
            ids += "," + member;
        }
        ids += "}";
        auto keyless = co_await pool.query(
            "SELECT u.id::text FROM users u WHERE u.id = ANY($1::uuid[]) AND NOT EXISTS "
            "(SELECT 1 FROM chat_identities i WHERE i.user_id = u.id)",
            params_of(ids));
        if (!keyless.rows.empty()) {
            throw http::http_error{http::status::not_found, "No chat key",
                                   "everyone in a conversation needs a chat key first"};
        }
    }
    for (const auto& member : member_ids) {
        if (co_await is_blocked(pool, actor.id, member)) {
            throw http::http_error{http::status::forbidden, "Blocked",
                                   "you cannot message this user"};
        }
    }
    const bool is_group = !std::string_view{title}.empty() || member_ids.size() > 1;
    if (!is_group) {
        // Reuse the existing DM between these two users.
        if (member_ids.size() == 1) {
            auto rows = co_await pool.query(
                "SELECT c.id::text FROM conversations c "
                "JOIN conversation_members a ON a.conversation_id = c.id AND a.user_id = $1::uuid "
                "JOIN conversation_members b ON b.conversation_id = c.id AND b.user_id = $2::uuid "
                "WHERE c.kind = 'dm'",
                params_of(actor.id, member_ids[0]));
            if (!rows.rows.empty()) {
                const std::string cid = *rows.rows[0].cells[0];
                if (existing != nullptr) {
                    *existing = true;
                }
                const auto list = co_await list_conversations(pool, actor, cid);
                if (!list.empty()) {
                    co_return list.front();
                }
            }
        }
    }
    std::string title_text{title};
    if (title_text.size() > 100) {
        throw http::http_error{http::status::bad_request, "Invalid title",
                               "title must be at most 100 characters"};
    }
    conversation_summary convo;
    convo.kind = is_group ? "group" : "dm";
    convo.title = title_text;
    co_await pool.with_transaction([&](db::session& tx) -> net::awaitable<void> {
        auto created = co_await tx.query(
            "INSERT INTO conversations (kind, title, created_by) VALUES ($1, $2, $3::uuid) "
            "RETURNING id::text",
            params_of(convo.kind, title_text, actor.id));
        convo.id = *created.rows[0].cells[0];
        co_await tx.query("INSERT INTO conversation_members (conversation_id, user_id) "
                          "VALUES ($1::uuid, $2::uuid)",
                          params_of(convo.id, actor.id));
        for (const auto& member : member_ids) {
            co_await tx.query("INSERT INTO conversation_members (conversation_id, user_id) "
                              "VALUES ($1::uuid, $2::uuid) ON CONFLICT DO NOTHING",
                              params_of(convo.id, member));
        }
        co_return;
    });
    if (existing != nullptr) {
        *existing = false;
    }
    convo.members.push_back(conversation_member_summary{
        .user_id = actor.id, .username = actor.username, .read_at = "", .presence = ""});
    for (const auto& member : member_ids) {
        if (member != actor.id) {
            convo.members.push_back(conversation_member_summary{
                .user_id = member, .username = "", .read_at = "", .presence = ""});
        }
    }
    // Federated members learn the conversation through the outbox; their
    // wrapped key bags ride the keys endpoint as 'membership' events.
    if (!my_domain.empty()) {
        // Members carry their chat public keys: the friend's applier creates
        // shadow identities with them, so the mirror-side member list can
        // wrap for everyone.
        auto remote = co_await pool.query(
            "SELECT u.username, u.domain, COALESCE(i.public_key, '') FROM conversation_members "
            "m JOIN users u ON u.id = m.user_id LEFT JOIN chat_identities i ON "
            "i.user_id = u.id WHERE m.conversation_id = $1::uuid AND u.domain <> ''",
            params_of(convo.id));
        std::vector<std::string> domains;
        for (const auto& row : remote.rows) {
            const std::string domain{*row.cells[1]};
            if (std::find(domains.begin(), domains.end(), domain) == domains.end()) {
                domains.push_back(domain);
            }
        }
        auto my_key_rows = co_await pool.query(
            "SELECT COALESCE(public_key, '') FROM chat_identities WHERE user_id = $1::uuid",
            {actor.id});
        const std::string my_key =
            my_key_rows.rows.empty()
                ? ""
                : (my_key_rows.rows[0].cells[0].has_value() ? *my_key_rows.rows[0].cells[0] : "");
        for (const auto& domain : domains) {
            json::array members;
            members.push_back(
                json::object{{"principal", fed_principal(actor.username, "", my_domain)},
                             {"public_key", my_key}});
            for (const auto& row : remote.rows) {
                members.push_back(json::object{
                    {"principal", fed_principal(*row.cells[0], *row.cells[1], my_domain)},
                    {"public_key", row.cells[2].has_value() ? *row.cells[2] : ""}});
            }
            co_await fed::outbox_append(
                pool, domain, "conversation",
                json::object{{"origin_uuid", convo.id},
                             {"kind", convo.kind},
                             {"title", convo.title},
                             {"created_by", fed_principal(actor.username, "", my_domain)},
                             {"members", std::move(members)}});
        }
    }
    co_return convo;
}

namespace {

net::awaitable<void> require_member(db::pool& pool, const auth::user& actor, std::string_view cid) {
    auto rows = co_await pool.query("SELECT 1 FROM conversation_members WHERE conversation_id = "
                                    "$1::uuid AND user_id = $2::uuid",
                                    params_of(std::string{cid}, actor.id));
    if (rows.rows.empty()) {
        throw http::http_error{http::status::not_found, "Conversation not found"};
    }
    co_return;
}

} // namespace

net::awaitable<std::vector<message_row>> list_messages(db::pool& pool, const auth::user& actor,
                                                       std::string_view cid) {
    co_await require_member(pool, actor, cid);
    auto rows =
        co_await pool.query("SELECT m.id::text, m.sender_id::text, "
                            "CASE WHEN u.domain = '' THEN u.username::text ELSE "
                            "(u.username || '@' || u.domain)::text END AS shown, "
                            "m.body, m.iv, m.created_at::text, m.key_generation "
                            "FROM messages m JOIN users u ON u.id = m.sender_id "
                            "WHERE m.conversation_id = $1::uuid ORDER BY m.created_at LIMIT 500",
                            params_of(std::string{cid}));
    std::vector<message_row> out;
    for (const auto& row : rows.rows) {
        out.push_back(message_row{.id = *row.cells[0],
                                  .sender_id = *row.cells[1],
                                  .sender_username = *row.cells[2],
                                  .body = *row.cells[3],
                                  .iv = *row.cells[4],
                                  .created_at = *row.cells[5],
                                  .key_generation = std::stoi(*row.cells[6])});
    }
    co_return out;
}

net::awaitable<message_row> send_message(db::pool& pool, const auth::user& actor,
                                         std::string_view cid, std::string_view blob,
                                         std::string_view iv, std::optional<int> key_generation,
                                         std::string_view my_domain) {
    co_await require_member(pool, actor, cid);
    // Client-side sealed bodies: base64 ciphertext of up to 8 KiB plaintext.
    if (blob.empty() || blob.size() > 16 * 1024 || iv.empty() || iv.size() > 64) {
        throw http::http_error{http::status::bad_request, "Invalid message",
                               "blob must be 1..16384 characters with a 1..64 character iv"};
    }
    // The message must carry the conversation's CURRENT key era — no other
    // value decrypts for the members the era was written for. A stale session
    // that missed a cut would otherwise keep producing ciphertext tagged a
    // deleted era: unreadable forever, so it is rejected instead. Callers
    // that know their era say so; one that does not (the tray) claims the
    // current era. Check and insert share a transaction so a concurrent era
    // write cannot slip between them.
    const std::string blob_text{blob};
    const std::string iv_text{iv};
    int era = 0;
    std::string message_id;
    std::string created_at;
    co_await pool.with_transaction([&](db::session& tx) -> net::awaitable<void> {
        auto era_rows =
            co_await tx.query("SELECT COALESCE(MAX(generation), 0) FROM conversation_keys "
                              "WHERE conversation_id = $1::uuid",
                              params_of(std::string{cid}));
        const int current_era = std::stoi(*era_rows.rows[0].cells[0]);
        era = key_generation.value_or(current_era);
        if (era != current_era) {
            throw http::http_error{http::status::bad_request, "Unknown key era",
                                   "key_generation must be the conversation's current era"};
        }
        auto rows = co_await tx.query(
            "INSERT INTO messages (conversation_id, sender_id, body, iv, key_generation) "
            "VALUES ($1::uuid, $2::uuid, $3, $4, $5) RETURNING id::text, created_at::text",
            params_of(std::string{cid}, actor.id, blob_text, iv_text, std::to_string(era)));
        message_id = *rows.rows[0].cells[0];
        created_at = *rows.rows[0].cells[1];
        co_return;
    });
    auto member_rows = co_await pool.query(
        "SELECT user_id::text FROM conversation_members WHERE conversation_id = $1::uuid",
        params_of(std::string{cid}));
    std::string others;
    for (const auto& row : member_rows.rows) {
        if (*row.cells[0] == actor.id) {
            continue;
        }
        if (!others.empty()) {
            others += ',';
        }
        others += *row.cells[0];
    }
    // One blocked-pair check across all other members instead of per-member
    // round trips in the chat hot path.
    if (!others.empty()) {
        auto blocked = co_await pool.query(
            "SELECT 1 FROM user_blocks WHERE (blocker = $1::uuid AND blocked = ANY($2::uuid[])) "
            "OR (blocker = ANY($2::uuid[]) AND blocked = $1::uuid)",
            params_of(actor.id, "{" + others + "}"));
        if (!blocked.rows.empty()) {
            throw http::http_error{http::status::forbidden, "Blocked",
                                   "you cannot message this user"};
        }
    }
    co_await pool.query("UPDATE conversation_members SET last_read_at = now() "
                        "WHERE conversation_id = $1::uuid AND user_id = $2::uuid",
                        params_of(std::string{cid}, actor.id));
    {
        std::vector<std::string> recipient_ids;
        recipient_ids.reserve(member_rows.rows.size());
        for (const auto& row : member_rows.rows) {
            if (*row.cells[0] != actor.id) {
                recipient_ids.push_back(*row.cells[0]);
            }
        }
        co_await notify_users(pool, recipient_ids, "message",
                              actor.username + " sent you a message", "", "#/messages",
                              std::string{cid});
    }
    if (!my_domain.empty()) {
        if (const auto convo = co_await fed_lookup(pool, cid); convo.has_value()) {
            const json::object payload{
                {"origin_uuid", convo->origin_uuid},
                {"uuid", message_id},
                {"sender", fed_principal(actor.username, "", my_domain)},
                {"body", blob_text},
                {"iv", iv_text},
                {"key_generation", era},
                {"created_at", created_at},
                {"title", fed_principal(actor.username, "", my_domain) + " sent you a message"},
                {"preview", ""},
            };
            for (const auto& domain : co_await fed_destinations(pool, *convo, my_domain)) {
                co_await fed::outbox_append(pool, domain, "message", payload);
            }
        }
    }
    co_return message_row{.id = message_id,
                          .sender_id = actor.id,
                          .sender_username = actor.username,
                          .body = blob_text,
                          .iv = iv_text,
                          .created_at = created_at,
                          .key_generation = era};
}

net::awaitable<void> mark_conversation_read(db::pool& pool, const auth::user& actor,
                                            std::string_view cid, std::string_view my_domain) {
    co_await require_member(pool, actor, cid);
    auto read_rows = co_await pool.query(
        "UPDATE conversation_members SET last_read_at = now() "
        "WHERE conversation_id = $1::uuid AND user_id = $2::uuid RETURNING last_read_at::text",
        params_of(std::string{cid}, actor.id));
    // Reading the conversation consumes its message notifications.
    co_await pool.query("DELETE FROM notifications WHERE user_id = $1::uuid AND kind = 'message' "
                        "AND subject_id = $2",
                        params_of(actor.id, std::string{cid}));
    if (!my_domain.empty() && !read_rows.rows.empty()) {
        if (const auto convo = co_await fed_lookup(pool, cid); convo.has_value()) {
            const json::object payload{
                {"origin_uuid", convo->origin_uuid},
                {"principal", fed_principal(actor.username, "", my_domain)},
                {"last_read_at", *read_rows.rows[0].cells[0]},
            };
            for (const auto& domain : co_await fed_destinations(pool, *convo, my_domain)) {
                co_await fed::outbox_append(pool, domain, "receipt", payload);
            }
        }
    }
    co_return;
}

// ---- notifications: manual deletion -----------------------------------------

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

net::awaitable<void> leave_conversation(db::pool& pool, const auth::user& actor,
                                        std::string_view cid, std::string_view my_domain) {
    if (!my_domain.empty()) {
        if (const auto convo = co_await fed_lookup(pool, cid);
            convo.has_value() && !convo->home_domain.empty()) {
            // The home owns membership; a mirror-side leave would desync it.
            throw http::http_error{http::status::bad_request, "Managed elsewhere",
                                   "membership is managed by the conversation's home server"};
        }
    }
    auto rows = co_await pool.query(
        "DELETE FROM conversation_members WHERE conversation_id = $1::uuid AND user_id = $2::uuid "
        "RETURNING 1",
        params_of(std::string{cid}, actor.id));
    if (rows.rows.empty()) {
        throw http::http_error{http::status::not_found, "Conversation not found"};
    }
    // The leaver's wraps go with them: no key re-write is needed, remaining
    // members keep every era they hold, and the leaver keeps only whatever
    // era keys are still in their own session.
    co_await pool.query(
        "DELETE FROM conversation_keys WHERE conversation_id = $1::uuid AND user_id = $2::uuid",
        params_of(std::string{cid}, actor.id));
    if (!my_domain.empty()) {
        if (const auto convo = co_await fed_lookup(pool, cid); convo.has_value()) {
            const json::object payload{
                {"origin_uuid", convo->origin_uuid},
                {"principal", fed_principal(actor.username, "", my_domain)},
                {"action", "remove"},
            };
            for (const auto& domain : co_await fed_destinations(pool, *convo, my_domain)) {
                co_await fed::outbox_append(pool, domain, "membership", payload);
            }
        }
    }
    // The last member out deletes the conversation: nobody can see (or
    // decrypt) it anymore, so the row would only linger as cruft.
    co_await pool.query(
        "DELETE FROM conversations c WHERE c.id = $1::uuid "
        "AND NOT EXISTS (SELECT 1 FROM conversation_members m WHERE m.conversation_id = c.id)",
        params_of(std::string{cid}));
    co_return;
}

net::awaitable<void> add_conversation_member(db::pool& pool, const auth::user& actor,
                                             std::string_view cid, std::string_view user_id) {
    co_await require_member(pool, actor, cid);
    if (co_await is_blocked(pool, actor.id, user_id)) {
        throw http::http_error{http::status::forbidden, "Blocked", "you cannot add this user"};
    }
    auto exists =
        co_await pool.query("SELECT 1 FROM users WHERE id = $1::uuid AND NOT disabled AND approved "
                            "AND deleted_at IS NULL",
                            params_of(std::string{user_id}));
    if (exists.rows.empty()) {
        throw http::http_error{http::status::not_found, "Unknown user"};
    }
    // A member without a chat identity can never be wrapped for: refuse the
    // add rather than admitting someone permanently locked out of the chat.
    auto keyed = co_await pool.query("SELECT 1 FROM chat_identities WHERE user_id = $1::uuid",
                                     params_of(std::string{user_id}));
    if (keyed.rows.empty()) {
        throw http::http_error{http::status::not_found, "No chat key",
                               "this user has not generated a chat key yet"};
    }
    co_await pool.query("INSERT INTO conversation_members (conversation_id, user_id) "
                        "VALUES ($1::uuid, $2::uuid) ON CONFLICT DO NOTHING",
                        params_of(std::string{cid}, std::string{user_id}));
    co_return;
}

net::awaitable<std::optional<chat_identity>> get_chat_identity(db::pool& pool,
                                                               const auth::user& actor) {
    auto rows = co_await pool.query(
        "SELECT public_key, blob, iv FROM chat_identities WHERE user_id = $1::uuid",
        params_of(actor.id));
    if (rows.rows.empty()) {
        co_return std::nullopt;
    }
    const auto& c = rows.rows[0].cells;
    co_return chat_identity{.public_key = *c[0], .blob = *c[1], .iv = *c[2]};
}

net::awaitable<void> put_chat_identity(db::pool& pool, const auth::user& actor,
                                       std::string_view public_key, std::string_view blob,
                                       std::string_view iv) {
    co_await pool.query(
        "INSERT INTO chat_identities (user_id, public_key, blob, iv) VALUES ($1::uuid, $2, $3, $4) "
        "ON CONFLICT (user_id) DO UPDATE SET public_key = $2, blob = $3, iv = $4, "
        "updated_at = now()",
        params_of(actor.id, std::string{public_key}, std::string{blob}, std::string{iv}));
    co_return;
}

net::awaitable<std::vector<member_key>>
list_conversation_member_keys(db::pool& pool, const auth::user& actor, std::string_view cid) {
    co_await require_member(pool, actor, cid);
    auto rows = co_await pool.query(
        "SELECT u.id::text, u.username, ci.public_key FROM conversation_members cm "
        "JOIN users u ON u.id = cm.user_id "
        "JOIN chat_identities ci ON ci.user_id = cm.user_id "
        "WHERE cm.conversation_id = $1::uuid ORDER BY u.username",
        params_of(std::string{cid}));
    std::vector<member_key> out;
    for (const auto& row : rows.rows) {
        out.push_back(member_key{
            .user_id = *row.cells[0], .username = *row.cells[1], .public_key = *row.cells[2]});
    }
    co_return out;
}

net::awaitable<std::vector<key_bag>> list_conversation_keys(db::pool& pool, const auth::user& actor,
                                                            std::string_view cid) {
    co_await require_member(pool, actor, cid);
    auto rows = co_await pool.query(
        "SELECT user_id::text, wrapped_by::text, blob, iv, generation FROM conversation_keys "
        "WHERE conversation_id = $1::uuid ORDER BY generation, user_id",
        params_of(std::string{cid}));
    std::vector<key_bag> out;
    for (const auto& row : rows.rows) {
        const auto& c = row.cells;
        out.push_back(key_bag{.user_id = *c[0],
                              .wrapped_by = *c[1],
                              .blob = *c[2],
                              .iv = *c[3],
                              .generation = std::stoi(*c[4])});
    }
    co_return out;
}

net::awaitable<int> put_conversation_keys(db::pool& pool, const auth::user& actor,
                                          std::string_view cid,
                                          const std::vector<std::pair<std::string, key_bag>>& bags,
                                          std::string_view mode, std::string_view my_domain) {
    co_await require_member(pool, actor, cid);
    if (bags.empty() || bags.size() > 64) {
        throw http::http_error{http::status::bad_request, "Invalid keys",
                               "bags must hold 1..64 entries"};
    }
    const bool extend = mode == "extend";
    if (!extend && mode != "replace") {
        throw http::http_error{http::status::bad_request, "Invalid mode",
                               "mode must be replace or extend"};
    }
    int era = 0;
    try {
        co_await pool.with_transaction([&](db::session& tx) -> net::awaitable<void> {
            auto era_rows =
                co_await tx.query("SELECT COALESCE(MAX(generation), -1) FROM conversation_keys "
                                  "WHERE conversation_id = $1::uuid",
                                  params_of(std::string{cid}));
            era = std::stoi(*era_rows.rows[0].cells[0]) + 1;
            if (!extend) {
                // Hard cut: the new era stands alone; wraps for older eras are
                // gone, so messages sealed under them become unreadable.
                co_await tx.query("DELETE FROM conversation_keys WHERE conversation_id = $1::uuid",
                                  params_of(std::string{cid}));
            }
            // Every bag must target a current member; wrapped_by is always the actor.
            for (const auto& [user_id, bag] : bags) {
                if (bag.user_id != user_id || bag.blob.empty() || bag.blob.size() > 4096 ||
                    bag.iv.empty() || bag.iv.size() > 64) {
                    throw http::http_error{http::status::bad_request, "Invalid bag"};
                }
                auto member = co_await tx.query(
                    "SELECT 1 FROM conversation_members WHERE conversation_id = $1::uuid "
                    "AND user_id = $2::uuid",
                    params_of(std::string{cid}, user_id));
                if (member.rows.empty()) {
                    throw http::http_error{http::status::bad_request, "Not a member",
                                           "key bags must target current conversation members"};
                }
            }
            for (const auto& [user_id, bag] : bags) {
                co_await tx.query("INSERT INTO conversation_keys "
                                  "(conversation_id, user_id, wrapped_by, blob, iv, generation) "
                                  "VALUES ($1::uuid, $2::uuid, $3::uuid, $4, $5, $6)",
                                  params_of(std::string{cid}, user_id, actor.id, bag.blob, bag.iv,
                                            std::to_string(era)));
            }
            co_return;
        });
    } catch (const db::error& err) {
        // Two concurrent writers picked the same era: the unique (conversation,
        // user, generation) key rejects the loser, which refetches and retries.
        if (err.sqlstate() == "23505") {
            throw http::http_error{http::status::conflict, "Keys changed",
                                   "another member wrote the key eras; fetch and retry"};
        }
        throw;
    }
    // Bags for remote members ride the outbox: the mirror installs them for
    // its own users so they can unwrap the era's conversation key.
    if (!my_domain.empty()) {
        if (const auto convo = co_await fed_lookup(pool, cid); convo.has_value()) {
            for (const auto& [user_id, bag] : bags) {
                auto target = co_await pool.query(
                    "SELECT u.username, u.domain, COALESCE(i.public_key, '') FROM users u "
                    "LEFT JOIN chat_identities i ON i.user_id = u.id WHERE u.id = $1::uuid",
                    params_of(user_id));
                if (target.rows.empty() || target.rows[0].cells[1]->empty()) {
                    continue; // local member: the bag lives here, nothing to ship
                }
                co_await fed::outbox_append(
                    pool, *target.rows[0].cells[1], "membership",
                    json::object{
                        {"origin_uuid", convo->origin_uuid},
                        {"principal", fed_principal(*target.rows[0].cells[0],
                                                    *target.rows[0].cells[1], my_domain)},
                        {"action", "add"},
                        // The mode rides along so the mirror applies the same
                        // cut: a replace means eras below this one are gone.
                        {"mode", extend ? "extend" : "replace"},
                        {"public_key",
                         target.rows[0].cells[2].has_value() ? *target.rows[0].cells[2] : ""},
                        {"wrapped", json::object{{"blob", bag.blob},
                                                 {"iv", bag.iv},
                                                 {"generation", era},
                                                 {"wrapped_by",
                                                  fed_principal(actor.username, "", my_domain)}}}});
            }
        }
    }
    co_return era;
}

// ---- office: WOPI host ---------------------------------------------------------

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

net::awaitable<std::vector<block_entry>> list_blocks(db::pool& pool, const auth::user& actor) {
    auto rows = co_await pool.query(
        "SELECT b.blocked::text, u.username, b.created_at::text FROM user_blocks b "
        "JOIN users u ON u.id = b.blocked WHERE b.blocker = $1::uuid ORDER BY b.created_at DESC",
        params_of(actor.id));
    std::vector<block_entry> out;
    for (const auto& row : rows.rows) {
        out.push_back(block_entry{
            .user_id = *row.cells[0], .username = *row.cells[1], .created_at = *row.cells[2]});
    }
    co_return out;
}

net::awaitable<block_entry> block_user(db::pool& pool, const auth::user& actor,
                                       std::string_view username) {
    const auto record = co_await auth::find_user_by_username(pool, username);
    if (!record.has_value()) {
        throw http::http_error{http::status::not_found, "Unknown user",
                               "no account with that username exists on this instance"};
    }
    if (record->u.id == actor.id) {
        throw http::http_error{http::status::bad_request, "Cannot block yourself"};
    }
    const std::string blocked_id = record->u.id;
    std::string created_at;
    co_await pool.with_transaction([&](db::session& tx) -> net::awaitable<void> {
        auto inserted = co_await tx.query(
            "INSERT INTO user_blocks (blocker, blocked) VALUES ($1::uuid, $2::uuid) "
            "ON CONFLICT DO NOTHING RETURNING created_at::text",
            params_of(actor.id, blocked_id));
        if (!inserted.rows.empty()) {
            created_at = *inserted.rows[0].cells[0];
        }
        // Remove me from every space the blocked user owns: direct grants…
        co_await tx.query(
            "DELETE FROM grants g USING spaces s "
            "WHERE g.space_id = s.id AND s.owner_id = $1::uuid AND g.principal_type = 'user' "
            "AND g.principal_id = $2::uuid",
            params_of(blocked_id, actor.id));
        // …and groups they own (group grants would keep the access alive).
        co_await tx.query(
            "DELETE FROM group_members m USING groups g "
            "WHERE m.group_id = g.id AND g.owner_id = $1::uuid AND m.user_id = $2::uuid",
            params_of(blocked_id, actor.id));
        // Conversations keep their members: the send path refuses delivery
        // between blocked users, which is the visible effect of the block.
        co_return;
    });
    co_return block_entry{
        .user_id = blocked_id, .username = record->u.username, .created_at = created_at};
}

net::awaitable<void> unblock_user(db::pool& pool, const auth::user& actor,
                                  std::string_view user_id) {
    auto rows = co_await pool.query(
        "DELETE FROM user_blocks WHERE blocker = $1::uuid AND blocked = $2::uuid RETURNING 1",
        params_of(actor.id, std::string{user_id}));
    if (rows.rows.empty()) {
        throw http::http_error{http::status::not_found, "Block not found"};
    }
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

// ---- recipe book spaces ---------------------------------------------------------

namespace {

std::vector<std::string> split_tags(const std::string& joined) {
    std::vector<std::string> out;
    std::size_t start = 0;
    while (start <= joined.size()) {
        const std::size_t comma = joined.find(',', start);
        const std::string tag =
            joined.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
        if (!tag.empty()) {
            out.push_back(tag);
        }
        if (comma == std::string::npos) {
            break;
        }
        start = comma + 1;
    }
    return out;
}

// image_urls are stored as a text[] joined by newline for transfer.
std::vector<std::string> split_lines(const std::string& joined) {
    std::vector<std::string> out;
    std::size_t start = 0;
    while (start <= joined.size()) {
        const std::size_t nl = joined.find('\n', start);
        const std::string line =
            joined.substr(start, nl == std::string::npos ? std::string::npos : nl - start);
        if (!line.empty()) {
            out.push_back(line);
        }
        if (nl == std::string::npos) {
            break;
        }
        start = nl + 1;
    }
    return out;
}

// Nutrition is a jsonb array of {label, value} rows, order preserved.
std::vector<std::pair<std::string, std::string>> parse_nutrition(const std::string& text) {
    std::vector<std::pair<std::string, std::string>> out;
    boost::system::error_code ec;
    const auto parsed = json::parse(text, ec);
    if (ec || !parsed.is_array()) {
        return out;
    }
    for (const auto& item : parsed.as_array()) {
        if (!item.is_object()) {
            continue;
        }
        const auto& obj = item.as_object();
        const auto* label = obj.if_contains("label");
        const auto* value = obj.if_contains("value");
        if (label != nullptr && value != nullptr && label->is_string() && value->is_string()) {
            out.emplace_back(std::string{label->as_string()}, std::string{value->as_string()});
        }
    }
    return out;
}

std::string nutrition_json(const std::vector<std::pair<std::string, std::string>>& rows) {
    json::array out;
    for (const auto& [label, value] : rows) {
        out.push_back(json::object{{"label", label}, {"value", value}});
    }
    return json::serialize(out);
}

recipe parse_recipe(const db::row& row) {
    recipe r;
    r.id = *row.cells[0];
    r.book_ids = split_tags(*row.cells[1]); // same comma-joined convention as tags
    r.title = *row.cells[2];
    r.description = *row.cells[3];
    const auto json_list = [](const std::string& text) {
        std::vector<std::string> out;
        boost::system::error_code ec;
        const auto parsed = json::parse(text, ec);
        if (!ec && parsed.is_array()) {
            for (const auto& item : parsed.as_array()) {
                if (item.is_string()) {
                    out.push_back(std::string{item.as_string()});
                }
            }
        }
        return out;
    };
    r.ingredients = json_list(*row.cells[4]);
    r.steps = json_list(*row.cells[5]);
    for (const auto& tag : split_tags(*row.cells[6])) {
        r.tags.push_back(tag);
    }
    r.servings = *row.cells[7];
    if (row.cells[8].has_value() && !row.cells[8]->empty()) {
        r.prep_minutes = std::stoi(*row.cells[8]);
    }
    if (row.cells[9].has_value() && !row.cells[9]->empty()) {
        r.cook_minutes = std::stoi(*row.cells[9]);
    }
    r.source_url = *row.cells[10];
    for (const auto& url : split_lines(*row.cells[11])) {
        if (!url.empty()) {
            r.image_urls.push_back(url);
        }
    }
    r.nutrition = parse_nutrition(*row.cells[14]);
    r.author = *row.cells[12];
    r.created_at = *row.cells[13];
    return r;
}

constexpr auto kRecipeSelect =
    "SELECT r.id::text, "
    "COALESCE((SELECT string_agg(m.book_id::text, ',') FROM recipe_book_members m "
    "WHERE m.recipe_id = r.id), ''), "
    "r.title, r.description, r.ingredients::text, r.steps::text, "
    "array_to_string(r.tags, ','), r.servings, r.prep_minutes::text, r.cook_minutes::text, "
    "r.source_url, array_to_string(r.image_urls, chr(10)), r.author, "
    "r.created_at::text, r.nutrition::text FROM recipes r ";

constexpr std::size_t kMaxIngredients = 100;
constexpr std::size_t kMaxSteps = 100;
constexpr std::size_t kMaxTags = 20;

// Tags double as a postgres array literal parameter, so the charset is closed.
bool valid_tag(std::string_view tag) {
    return !tag.empty() && tag.size() <= 30 &&
           tag.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789 -") ==
               std::string_view::npos;
}

std::string tags_array_literal(const std::vector<std::string>& tags) {
    std::string out = "{";
    for (std::size_t i = 0; i < tags.size(); i++) {
        if (i > 0) {
            out += ",";
        }
        out += tags[i];
    }
    return out + "}";
}

constexpr std::size_t kMaxBooksPerRecipe = 20;

// One canonical spelling per concept: lowercase, single inner spaces, no
// edge spaces or hyphens, de-duplicated. " Cake " and "cake" unify here.
std::vector<std::string> canonical_tags(std::vector<std::string> tags) {
    std::vector<std::string> out;
    for (auto& tag : tags) {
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

constexpr std::size_t kMaxRecipeImageBytes = 8 * 1024 * 1024;

// Uploaded recipe pictures are served from inside the API; scraped ones are
// plain http(s) links. Both spellings are allowed in image_url.
bool valid_recipe_image_url(std::string_view url) {
    if (url.starts_with("/api/v1/spaces/") && url.size() <= 200) {
        return true;
    }
    return url.substr(0, 4) == "http" && url.size() <= 2000;
}

const recipe_input& validate_recipe(const recipe_input& input) {
    if (input.title.empty() || input.title.size() > 200) {
        throw http::http_error{http::status::bad_request, "Invalid recipe",
                               "title must be 1..200 characters"};
    }
    if (input.description.size() > 8 * 1024) {
        throw http::http_error{http::status::bad_request, "Invalid recipe",
                               "description must be at most 8192 characters"};
    }
    if (input.ingredients.size() > kMaxIngredients) {
        throw http::http_error{http::status::bad_request, "Invalid recipe",
                               "at most 100 ingredients"};
    }
    for (const auto& ingredient : input.ingredients) {
        if (ingredient.size() > 500) {
            throw http::http_error{http::status::bad_request, "Invalid recipe",
                                   "ingredient lines must be at most 500 characters"};
        }
    }
    if (input.steps.size() > kMaxSteps) {
        throw http::http_error{http::status::bad_request, "Invalid recipe", "at most 100 steps"};
    }
    for (const auto& step : input.steps) {
        if (step.size() > 4000) {
            throw http::http_error{http::status::bad_request, "Invalid recipe",
                                   "step lines must be at most 4000 characters"};
        }
    }
    if (input.tags.size() > kMaxTags) {
        throw http::http_error{http::status::bad_request, "Invalid recipe", "at most 20 tags"};
    }
    for (const auto& tag : input.tags) {
        if (!valid_tag(tag)) {
            throw http::http_error{
                http::status::bad_request, "Invalid tag",
                "tags are 1..30 characters of lowercase letters, digits, spaces and hyphens"};
        }
    }
    if (input.servings.size() > 50) {
        throw http::http_error{http::status::bad_request, "Invalid recipe",
                               "servings must be at most 50 characters"};
    }
    if (input.source_url.size() > 2000 ||
        (!input.source_url.empty() && input.source_url.substr(0, 4) != "http")) {
        throw http::http_error{http::status::bad_request, "Invalid recipe",
                               "source_url must be http(s) and under 2000 characters"};
    }
    if (input.image_urls.size() > 8) {
        throw http::http_error{http::status::bad_request, "Invalid recipe",
                               "at most 8 pictures per recipe"};
    }
    for (const std::string_view url : input.image_urls) {
        if (!valid_recipe_image_url(url)) {
            throw http::http_error{http::status::bad_request, "Invalid recipe",
                                   "pictures must be uploaded images or http(s) links"};
        }
    }
    if (input.nutrition.size() > 16) {
        throw http::http_error{http::status::bad_request, "Invalid recipe",
                               "at most 16 nutrition rows"};
    }
    for (const auto& [label, value] : input.nutrition) {
        if (label.empty() || label.size() > 30 || value.empty() || value.size() > 60) {
            throw http::http_error{http::status::bad_request, "Invalid recipe",
                                   "nutrition labels are 1..30 and values 1..60 characters"};
        }
    }
    if (input.book_ids.size() > kMaxBooksPerRecipe) {
        throw http::http_error{http::status::bad_request, "Invalid recipe",
                               "a recipe can be filed in at most 20 books"};
    }
    return input;
}

// Every book a recipe is filed into must belong to the same space.
net::awaitable<void> validate_book_ids(db::pool& pool, std::string_view sid,
                                       const std::vector<std::string>& book_ids) {
    if (book_ids.empty()) {
        co_return;
    }
    std::string literal = "{";
    for (std::size_t i = 0; i < book_ids.size(); i++) {
        if (i > 0) {
            literal += ",";
        }
        literal += book_ids[i];
    }
    literal += "}";
    auto rows = co_await pool.query(
        "SELECT count(*) FROM recipe_books WHERE space_id = $1::uuid AND id = ANY($2::uuid[])",
        {std::string{sid}, literal});
    if (std::stoll(*rows.rows[0].cells[0]) != static_cast<std::int64_t>(book_ids.size())) {
        throw http::http_error{http::status::bad_request, "Invalid recipe",
                               "book_ids must be books in this space"};
    }
    co_return;
}

void apply_recipe_rights(recipe& r, access_role role, const auth::user& actor) {
    const bool elevated = role >= access_role::owner || actor.role == "admin";
    r.can_delete = elevated || r.author == actor.username;
    r.can_edit = role >= access_role::editor || elevated || r.author == actor.username;
}

// Drops the uploaded picture an internal image_url points at and releases its
// chunk. External links are ignored.
net::awaitable<void> forget_recipe_image(db::pool& pool, store::store& storage,
                                         std::string_view sid, std::string_view image_url) {
    constexpr std::string_view kPrefix = "/api/v1/spaces/";
    const std::string_view url{image_url};
    if (!url.starts_with(kPrefix)) {
        co_return;
    }
    const std::size_t last = url.rfind('/');
    if (last == std::string_view::npos || last + 37 != url.size()) {
        co_return; // not an id-shaped recipe-images path
    }
    // Only drop the picture when no recipe in the space still references it:
    // image ids travel in recipe bodies, and dropping a sibling recipe's
    // picture by id was an editor-visible destruct act. Billing follows the
    // same decision.
    const std::string image_id{url.substr(last + 1)};
    auto rows =
        co_await pool.query("DELETE FROM recipe_images WHERE id = $1::uuid AND space_id = $2::uuid "
                            "AND NOT EXISTS (SELECT 1 FROM recipes r WHERE r.space_id = $2::uuid "
                            "AND EXISTS (SELECT 1 FROM unnest(r.image_urls) AS u WHERE u LIKE "
                            "'%' || $1)) "
                            "RETURNING encode(chunk_hash, 'hex'), size::text",
                            {image_id, std::string{sid}});
    for (const auto& row : rows.rows) {
        co_await storage.dec_ref(*row.cells[0]);
        co_await pool.query("UPDATE users SET used_bytes = used_bytes - $1 WHERE id = "
                            "(SELECT owner_id FROM spaces WHERE id = $2::uuid)",
                            {row.cells[1].value_or("0"), std::string{sid}});
    }
    co_return;
}

json::value string_list(const std::vector<std::string>& items) {
    json::array out;
    for (const auto& item : items) {
        out.push_back(json::value{item});
    }
    return out;
}

} // namespace

net::awaitable<std::vector<recipe>> list_recipes(db::pool& pool, const auth::user& actor,
                                                 std::string_view sid, std::string_view q,
                                                 std::string_view tag, std::string_view book) {
    const access_role role = co_await role_on_space(pool, actor, sid);
    if (role < access_role::viewer) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    std::string book_filter{book};
    if (book_filter.empty()) {
        book_filter = "all";
    }
    auto rows = co_await pool.query(
        std::string{kRecipeSelect} +
            "WHERE r.space_id = $1::uuid "
            "AND ($2 = '' OR r.title ILIKE '%' || $2 || '%' OR r.description ILIKE '%' || $2 || "
            "'%') "
            "AND ($3 = '' OR $3 = ANY(r.tags)) "
            "AND ($4 = 'all' OR ($4 = 'none' AND NOT EXISTS (SELECT 1 FROM recipe_book_members m "
            "WHERE m.recipe_id = r.id)) OR EXISTS (SELECT 1 FROM recipe_book_members m WHERE "
            "m.recipe_id = r.id AND m.book_id::text = $4)) "
            "ORDER BY r.created_at DESC LIMIT 500",
        {[&] {
            std::vector<std::optional<std::string>> params;
            params.reserve(4);
            params.emplace_back(std::string{sid});
            params.emplace_back(std::string{q});
            params.emplace_back(std::string{tag});
            params.emplace_back(std::move(book_filter));
            return params;
        }()});
    std::vector<recipe> out;
    for (const auto& row : rows.rows) {
        auto r = parse_recipe(row);
        apply_recipe_rights(r, role, actor);
        out.push_back(std::move(r));
    }
    co_return out;
}

net::awaitable<recipe> create_recipe(db::pool& pool, const auth::user& actor, std::string_view sid,
                                     recipe_input input) {
    if ((co_await role_on_space(pool, actor, sid)) < access_role::editor) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    input.tags = canonical_tags(std::move(input.tags));
    validate_recipe(input);
    co_await validate_book_ids(pool, sid, input.book_ids);
    std::string rid;
    co_await pool.with_transaction([&](db::session& tx) -> net::awaitable<void> {
        auto rows = co_await tx.query(
            "INSERT INTO recipes (space_id, title, description, ingredients, steps, tags, "
            "servings, prep_minutes, cook_minutes, source_url, image_urls, nutrition, "
            "author) "
            "VALUES ($1::uuid, $2, $3, $4::jsonb, $5::jsonb, $6::text[], $7, $8, $9, $10, "
            "$11::text[], $12::jsonb, $13) RETURNING id::text",
            {[&] {
                std::vector<std::optional<std::string>> params;
                params.reserve(13);
                params.emplace_back(std::string{sid});
                params.emplace_back(input.title);
                params.emplace_back(input.description);
                params.emplace_back(json::serialize(string_list(input.ingredients)));
                params.emplace_back(json::serialize(string_list(input.steps)));
                params.emplace_back(tags_array_literal(input.tags));
                params.emplace_back(input.servings);
                params.emplace_back(
                    input.prep_minutes.has_value()
                        ? std::optional<std::string>{std::to_string(*input.prep_minutes)}
                        : std::nullopt);
                params.emplace_back(
                    input.cook_minutes.has_value()
                        ? std::optional<std::string>{std::to_string(*input.cook_minutes)}
                        : std::nullopt);
                params.emplace_back(input.source_url);
                params.emplace_back(tags_array_literal(input.image_urls));
                params.emplace_back(nutrition_json(input.nutrition));
                params.emplace_back(actor.username);
                return params;
            }()});
        rid = *rows.rows[0].cells[0];
        for (const auto& book_id : input.book_ids) {
            co_await tx.query("INSERT INTO recipe_book_members (recipe_id, book_id) "
                              "VALUES ($1::uuid, $2::uuid) ON CONFLICT DO NOTHING",
                              {rid, book_id});
        }
        co_return;
    });
    co_return co_await get_recipe(pool, actor, sid, rid);
}

net::awaitable<recipe> get_recipe(db::pool& pool, const auth::user& actor, std::string_view sid,
                                  std::string_view rid) {
    const access_role role = co_await role_on_space(pool, actor, sid);
    if (role < access_role::viewer) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    auto rows = co_await pool.query(std::string{kRecipeSelect} +
                                        "WHERE r.id = $1::uuid AND r.space_id = $2::uuid",
                                    {std::string{rid}, std::string{sid}});
    if (rows.rows.empty()) {
        throw http::http_error{http::status::not_found, "Recipe not found"};
    }
    recipe r = parse_recipe(rows.rows[0]);
    apply_recipe_rights(r, role, actor);
    co_return r;
}

net::awaitable<recipe> update_recipe(db::pool& pool, store::store& storage, const auth::user& actor,
                                     std::string_view sid, std::string_view rid,
                                     recipe_input input) {
    const access_role role = co_await role_on_space(pool, actor, sid);
    if (role < access_role::viewer) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    input.tags = canonical_tags(std::move(input.tags));
    validate_recipe(input);
    co_await validate_book_ids(pool, sid, input.book_ids);
    auto existing =
        co_await pool.query("SELECT author, array_to_string(image_urls, chr(10)) FROM recipes "
                            "WHERE id = $1::uuid AND space_id = $2::uuid",
                            {std::string{rid}, std::string{sid}});
    if (existing.rows.empty()) {
        throw http::http_error{http::status::not_found, "Recipe not found"};
    }
    const std::vector<std::string> old_images = split_lines(*existing.rows[0].cells[1]);
    recipe probe;
    probe.author = *existing.rows[0].cells[0];
    apply_recipe_rights(probe, role, actor);
    if (!probe.can_edit) {
        throw http::http_error{http::status::forbidden, "Forbidden",
                               "only the author or a space editor can edit this recipe"};
    }
    co_await pool.with_transaction([&](db::session& tx) -> net::awaitable<void> {
        auto rows = co_await tx.query(
            "UPDATE recipes SET title = $1, description = $2, ingredients = $3::jsonb, "
            "steps = $4::jsonb, tags = $5::text[], servings = $6, prep_minutes = $7, "
            "cook_minutes = $8, source_url = $9, image_urls = $10::text[], "
            "nutrition = $11::jsonb WHERE id = $12::uuid AND space_id = $13::uuid RETURNING 1",
            {[&] {
                std::vector<std::optional<std::string>> params;
                params.reserve(13);
                params.emplace_back(input.title);
                params.emplace_back(input.description);
                params.emplace_back(json::serialize(string_list(input.ingredients)));
                params.emplace_back(json::serialize(string_list(input.steps)));
                params.emplace_back(tags_array_literal(input.tags));
                params.emplace_back(input.servings);
                params.emplace_back(
                    input.prep_minutes.has_value()
                        ? std::optional<std::string>{std::to_string(*input.prep_minutes)}
                        : std::nullopt);
                params.emplace_back(
                    input.cook_minutes.has_value()
                        ? std::optional<std::string>{std::to_string(*input.cook_minutes)}
                        : std::nullopt);
                params.emplace_back(input.source_url);
                params.emplace_back(tags_array_literal(input.image_urls));
                params.emplace_back(nutrition_json(input.nutrition));
                params.emplace_back(std::string{rid});
                params.emplace_back(std::string{sid});
                return params;
            }()});
        if (rows.rows.empty()) {
            throw http::http_error{http::status::not_found, "Recipe not found"};
        }
        // Membership is rewritten wholesale: the input lists every book.
        co_await tx.query("DELETE FROM recipe_book_members WHERE recipe_id = $1::uuid",
                          {std::string{rid}});
        for (const auto& book_id : input.book_ids) {
            co_await tx.query("INSERT INTO recipe_book_members (recipe_id, book_id) "
                              "VALUES ($1::uuid, $2::uuid) ON CONFLICT DO NOTHING",
                              {std::string{rid}, book_id});
        }
        co_return;
    });
    for (const auto& url : old_images) {
        if (std::find(input.image_urls.begin(), input.image_urls.end(), url) ==
            input.image_urls.end()) {
            co_await forget_recipe_image(pool, storage, sid, url);
        }
    }
    co_return co_await get_recipe(pool, actor, sid, rid);
}

net::awaitable<void> delete_recipe(db::pool& pool, store::store& storage, const auth::user& actor,
                                   std::string_view sid, std::string_view rid) {
    const access_role role = co_await role_on_space(pool, actor, sid);
    if (role < access_role::viewer) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    auto rows = co_await pool.query(
        "DELETE FROM recipes WHERE id = $1::uuid AND space_id = $2::uuid "
        "AND ($3 OR author = $4 OR $5) "
        "RETURNING array_to_string(image_urls, chr(10))",
        {std::string{rid}, std::string{sid}, role >= access_role::owner ? "true" : "false",
         actor.username, actor.role == "admin" ? "true" : "false"});
    if (rows.rows.empty()) {
        throw http::http_error{http::status::not_found, "Recipe not found"};
    }
    for (const auto& url : split_lines(*rows.rows[0].cells[0])) {
        co_await forget_recipe_image(pool, storage, sid, url);
    }
    co_return;
}

net::awaitable<std::vector<recipe_book>> list_recipe_books(db::pool& pool, const auth::user& actor,
                                                           std::string_view sid) {
    if ((co_await role_on_space(pool, actor, sid)) < access_role::viewer) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    auto rows =
        co_await pool.query("SELECT b.id::text, b.name, "
                            "(SELECT count(*) FROM recipe_book_members m "
                            "WHERE m.book_id = b.id)::text "
                            "FROM recipe_books b WHERE b.space_id = $1::uuid ORDER BY b.name",
                            {std::string{sid}});
    std::vector<recipe_book> out;
    for (const auto& row : rows.rows) {
        out.push_back(recipe_book{
            .id = *row.cells[0], .name = *row.cells[1], .recipes = std::stoll(*row.cells[2])});
    }
    co_return out;
}

net::awaitable<recipe_book> create_recipe_book(db::pool& pool, const auth::user& actor,
                                               std::string_view sid, std::string_view name) {
    if ((co_await role_on_space(pool, actor, sid)) < access_role::editor) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    validate_name(name);
    auto rows =
        co_await pool.query("INSERT INTO recipe_books (space_id, name) VALUES ($1::uuid, $2) "
                            "RETURNING id::text, name, '0'::text",
                            {std::string{sid}, std::string{name}});
    const auto& r = rows.rows[0].cells;
    co_return recipe_book{.id = *r[0], .name = *r[1], .recipes = 0};
}

net::awaitable<void> delete_recipe_book(db::pool& pool, const auth::user& actor,
                                        std::string_view sid, std::string_view bid) {
    if ((co_await role_on_space(pool, actor, sid)) < access_role::editor) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    // Deleting a book leaves its recipes in place; memberships cascade away.
    auto rows = co_await pool.query(
        "DELETE FROM recipe_books WHERE id = $1::uuid AND space_id = $2::uuid RETURNING 1",
        {std::string{bid}, std::string{sid}});
    if (rows.rows.empty()) {
        throw http::http_error{http::status::not_found, "Book not found"};
    }
    co_return;
}

net::awaitable<recipe_image> upload_recipe_image(db::pool& pool, store::store& storage,
                                                 const auth::user& actor, std::string_view sid,
                                                 std::string_view mime,
                                                 std::span<const std::byte> bytes) {
    if ((co_await role_on_space(pool, actor, sid)) < access_role::editor) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    static constexpr std::array<std::string_view, 5> kMimes{"image/jpeg", "image/png", "image/webp",
                                                            "image/gif", "image/avif"};
    if (std::ranges::find(kMimes, mime) == kMimes.end()) {
        throw http::http_error{http::status::bad_request, "Unsupported image type",
                               "use jpeg, png, webp, gif or avif"};
    }
    if (bytes.empty() || bytes.size() > kMaxRecipeImageBytes) {
        throw http::http_error{http::status::bad_request, "Invalid image",
                               "image must be between 1 byte and 8 MiB"};
    }
    // Recipe pictures share the space owner's quota like any other content:
    // unbilled, they were an uncapped storage side door.
    const auto billing = co_await pool.query(
        "SELECT owner_id::text FROM spaces WHERE id = $1::uuid", {std::string{sid}});
    const auto charged = co_await pool.query(
        "UPDATE users SET used_bytes = used_bytes + $1 WHERE id = $2::uuid "
        "AND (quota_bytes = 0 OR used_bytes + $1::bigint <= quota_bytes) RETURNING 1",
        {std::to_string(bytes.size()), *billing.rows[0].cells[0]});
    if (charged.rows.empty()) {
        throw http::http_error{http::status::payload_too_large, "Quota exceeded",
                               "image would exceed the storage quota"};
    }
    const std::string hash = co_await storage.ingest_plain(bytes);
    co_await storage.inc_ref(hash);
    auto rows = co_await pool.query(
        "INSERT INTO recipe_images (space_id, mime, size, chunk_hash, uploaded_by) "
        "VALUES ($1::uuid, $2, $3, decode($4, 'hex'), $5) "
        "RETURNING id::text, mime, size::text",
        {std::string{sid}, std::string{mime}, std::to_string(bytes.size()), hash, actor.username});
    const auto& r = rows.rows[0].cells;
    co_return recipe_image{.id = *r[0], .mime = *r[1], .size = std::stoll(*r[2])};
}

net::awaitable<std::vector<tag_usage>> list_recipe_tags(db::pool& pool, const auth::user& actor,
                                                        std::string_view sid) {
    if ((co_await role_on_space(pool, actor, sid)) < access_role::viewer) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    auto rows = co_await pool.query("SELECT t, count(*)::text FROM recipes r, unnest(r.tags) AS t "
                                    "WHERE r.space_id = $1::uuid GROUP BY t "
                                    "ORDER BY count(*) DESC, t LIMIT 500",
                                    {std::string{sid}});
    std::vector<tag_usage> out;
    for (const auto& row : rows.rows) {
        out.push_back(tag_usage{.tag = *row.cells[0], .recipes = std::stoll(*row.cells[1])});
    }
    co_return out;
}

net::awaitable<std::int64_t> rename_recipe_tag(db::pool& pool, const auth::user& actor,
                                               std::string_view sid, std::string_view from,
                                               std::string_view to) {
    if ((co_await role_on_space(pool, actor, sid)) < access_role::editor) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    const std::vector<std::string> target_tags = canonical_tags({std::string{to}});
    if (target_tags.empty() || !valid_tag(target_tags.front())) {
        throw http::http_error{
            http::status::bad_request, "Invalid tag",
            "tags are 1..30 characters of lowercase letters, digits, spaces and hyphens"};
    }
    // Renaming onto an existing tag merges: arrays re-aggregate distinct.
    auto rows =
        co_await pool.query("UPDATE recipes r SET tags = (SELECT array_agg(DISTINCT t) FROM "
                            "(SELECT unnest(array_remove(r.tags, $2)) AS t UNION ALL "
                            "SELECT $3 WHERE $2 = ANY(r.tags)) s) "
                            "WHERE r.space_id = $1::uuid AND $2 = ANY(r.tags) RETURNING 1",
                            {std::string{sid}, std::string{from}, target_tags.front()});
    co_return static_cast<std::int64_t>(rows.rows.size());
}

net::awaitable<std::int64_t> delete_recipe_tag(db::pool& pool, const auth::user& actor,
                                               std::string_view sid, std::string_view tag) {
    if ((co_await role_on_space(pool, actor, sid)) < access_role::editor) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    auto rows = co_await pool.query(
        "UPDATE recipes SET tags = COALESCE(array_remove(tags, $2), '{}'::text[]) "
        "WHERE space_id = $1::uuid AND $2 = ANY(tags) RETURNING 1",
        {std::string{sid}, std::string{tag}});
    co_return static_cast<std::int64_t>(rows.rows.size());
}

net::awaitable<recipe_image_data> recipe_image_content(db::pool& pool, store::store& storage,
                                                       const auth::user& actor,
                                                       std::string_view sid, std::string_view iid) {
    if ((co_await role_on_space(pool, actor, sid)) < access_role::viewer) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    auto rows = co_await pool.query("SELECT mime, encode(chunk_hash, 'hex') FROM recipe_images "
                                    "WHERE id = $1::uuid AND space_id = $2::uuid",
                                    {std::string{iid}, std::string{sid}});
    if (rows.rows.empty()) {
        throw http::http_error{http::status::not_found, "Image not found"};
    }
    co_return recipe_image_data{.mime = *rows.rows[0].cells[0],
                                .bytes = co_await storage.get(*rows.rows[0].cells[1])};
}

} // namespace ether::sync
