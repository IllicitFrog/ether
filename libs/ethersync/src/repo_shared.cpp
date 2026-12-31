#include "repo_shared.hpp"

#include <ether/http/problem.hpp>

#include <boost/json.hpp>

#include <algorithm>

namespace ether::sync {

namespace auth = ether::auth;
namespace db = ether::db;
namespace http = ether::http;
namespace json = boost::json;

net::awaitable<void> notify_user(db::pool& pool, std::string_view user_id, std::string_view kind,
                                 std::string_view title, std::string_view body,
                                 std::string_view link, std::string_view subject_id) {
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
                                  std::string_view subject_id) {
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

space_info parse_space(const db::row& row) {
    space_info info;
    info.id = *row.cells[0];
    info.name = *row.cells[1];
    info.retention_versions = std::stoll(*row.cells[2]);
    info.seq = row.cells[3]->empty() ? 0 : std::stoll(*row.cells[3]);
    info.created_at = *row.cells[4];
    info.kind = row.cells.size() > 5 ? row.cells[5].value_or("files") : "files";
    info.notify = row.cells.size() > 6 && *row.cells[6] == "1";
    if (row.cells.size() > 7) {
        for (const auto& name : json::parse(row.cells[7].value_or("[]")).as_array()) {
            info.groups.emplace_back(name.as_string().c_str());
        }
    }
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

net::awaitable<node_info> fetch_node(db::pool& pool, std::string_view nid) {
    require_uuid(nid);
    auto rows =
        co_await pool.query(std::string{kNodeSelect} + "WHERE n.id = $1::uuid", {std::string{nid}});
    if (rows.rows.empty()) {
        throw http::http_error{http::status::not_found, "Node not found"};
    }
    co_return parse_node(rows.rows[0]);
}

bool can_manage(access_role role, const auth::user& actor) {
    return role >= access_role::owner || actor.role == "admin";
}

// Both chunk gates' grant clause: the actor owns a live space holding the chunk
// or holds a user/group grant on the space/node; soft-deleted spaces stay invisible.
net::awaitable<bool> readable_chunk(db::pool& pool, const std::string& actor_id,
                                    const std::string& hash_hex) {
    std::string sql =
        "SELECT 1 FROM chunk_refs cr "
        "JOIN versions v ON v.id = cr.version_id "
        "JOIN nodes n ON n.id = v.node_id "
        "JOIN spaces s ON s.id = n.space_id AND s.deleted_at IS NULL "
        "WHERE cr.chunk_id = decode($1, 'hex') "
        "AND (s.owner_id = $2::uuid "
        "  OR EXISTS (SELECT 1 FROM grants g "
        "             WHERE g.space_id = s.id "
        "               AND (g.node_id IS NULL OR g.node_id = n.id) "
        "               AND ((g.principal_type = 'user' AND g.principal_id = $2::uuid) "
        "                 OR (g.principal_type = 'group' AND g.principal_id IN "
        "                     (SELECT group_id FROM group_members "
        "                      WHERE user_id = $2::uuid))))) "
        "LIMIT 1";
    auto known = co_await pool.query(std::move(sql), {hash_hex, actor_id});
    co_return !known.rows.empty();
}

net::awaitable<bool> may_reference_chunks(db::pool& pool, const std::string& actor_id,
                                          const std::vector<std::string>& hash_hexes) {
    if (hash_hexes.empty()) {
        co_return true;
    }
    std::string joined;
    for (const auto& hash : hash_hexes) {
        if (!joined.empty()) {
            joined += ',';
        }
        joined += hash;
    }
    // Bounded manifests: one unnest pass answers for every chunk. The row
    // must exist AND the user must have staged it or hold a read grant.
    auto rows = co_await pool.query(
        "SELECT count(*) = cardinality($1::text[]) FROM unnest($1::text[]) AS h "
        "JOIN chunks ON chunks.hash = decode(h, 'hex') "
        "WHERE (EXISTS (SELECT 1 FROM chunk_uploads cu "
        "               WHERE cu.user_id = $2::uuid AND cu.hash = chunks.hash) "
        "  OR EXISTS (SELECT 1 FROM chunk_refs cr "
        "             JOIN versions v ON v.id = cr.version_id "
        "             JOIN nodes n ON n.id = v.node_id "
        "             JOIN spaces s ON s.id = n.space_id AND s.deleted_at IS NULL "
        "             WHERE cr.chunk_id = chunks.hash "
        "             AND (s.owner_id = $2::uuid "
        "               OR EXISTS (SELECT 1 FROM grants g "
        "                          WHERE g.space_id = s.id "
        "                            AND (g.node_id IS NULL OR g.node_id = n.id) "
        "                            AND ((g.principal_type = 'user' AND g.principal_id = "
        "$2::uuid) "
        "                              OR (g.principal_type = 'group' AND g.principal_id IN "
        "                                  (SELECT group_id FROM group_members "
        "                                   WHERE user_id = $2::uuid)))))))",
        {"{" + joined + "}", actor_id});
    co_return !rows.rows.empty() && *rows.rows[0].cells[0] == "t";
}

net::awaitable<void> record_chunk_uploads(db::pool& pool, const std::string& user_id,
                                          const std::vector<std::string>& hash_hexes) {
    if (hash_hexes.empty()) {
        co_return;
    }
    std::string joined;
    for (const auto& hash : hash_hexes) {
        if (!joined.empty()) {
            joined += ',';
        }
        joined += hash;
    }
    co_await pool.query("INSERT INTO chunk_uploads (user_id, hash) "
                        "SELECT $1::uuid, decode(h, 'hex') FROM unnest($2::text[]) AS h "
                        "ON CONFLICT DO NOTHING",
                        {user_id, "{" + joined + "}"});
    // The 7-day TTL covers in-flight uploads; the 512-row cap bounds how
    // many stored bytes one user can keep hostage in pending state.
    co_await pool.query("DELETE FROM chunk_uploads WHERE user_id = $1 AND ("
                        "  created_at < now() - interval '7 days'"
                        "  OR hash NOT IN (SELECT hash FROM chunk_uploads WHERE user_id = $1 "
                        "                  ORDER BY created_at DESC LIMIT 512))",
                        {user_id});
}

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

} // namespace ether::sync
