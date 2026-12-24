// Repo core: spaces, instance settings and grace-period purges, shares,
// thumbnails and search. Sibling repo_*.cpp files share the internal
// plumbing in repo_shared.hpp; the public contract is ether/sync/repo.hpp.
#include "ether/sync/repo.hpp"
#include "repo_shared.hpp"

#include <ether/http/problem.hpp>
#include <ether/sync/federation.hpp>

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <boost/json.hpp>

#include <argon2.h>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <ether/auth/password.hpp>

#include <set>

namespace store = ether::store;
namespace json = boost::json;

namespace ether::sync {

namespace auth = ether::auth;
namespace json = boost::json;
namespace db = ether::db;
namespace http = ether::http;

net::awaitable<space_info> create_space(db::pool& pool, const auth::user& actor,
                                        std::string_view name, std::string_view kind) {
    validate_name(name);
    if (!known_space_kind(kind)) {
        throw http::http_error{
            http::status::bad_request, "Unknown space kind",
            "kind must be one of: files, gallery, board, calendar, recipe, notes, "
            "office, contacts, rss, diagrams, audio"};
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
        std::string{"SELECT s.id::text, s.name, s.retention_versions::text, "} +
            "(SELECT COALESCE(MAX(seq), 0) FROM journal WHERE space_id = s.id)::text, "
            "s.created_at::text, s.kind, "
            "EXISTS (SELECT 1 FROM space_notify n WHERE n.user_id = $1::uuid "
            "AND n.space_id = s.id)::int::text, " +
            std::string{kSpaceGroupsSelect} +
            " FROM spaces s "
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
        "'registration_mode', 'feed_poll_minutes', 'mb_contact', "
        "'session_ttl_days', 'session_sliding')");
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
        } else if (key == "feed_poll_minutes") {
            try {
                out.feed_poll_minutes = std::stoi(val);
            } catch (const std::exception&) {
            }
        } else if (key == "mb_contact") {
            out.mb_contact = val;
        } else if (key == "session_ttl_days") {
            try {
                out.session_ttl_days = std::stoi(val);
            } catch (const std::exception&) {
            }
        } else if (key == "session_sliding" && (val == "true" || val == "false")) {
            out.session_sliding = val == "true";
        }
    }
    out.space_grace_days = std::clamp(out.space_grace_days, 0, 3650);
    out.user_grace_days = std::clamp(out.user_grace_days, 0, 3650);
    out.trash_grace_days = std::clamp(out.trash_grace_days, 0, 3650);
    out.feed_poll_minutes = std::clamp(out.feed_poll_minutes, 5, 1440);
    out.session_ttl_days = std::clamp(out.session_ttl_days, 1, 365);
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

net::awaitable<void> write_mb_contact(db::pool& pool, std::string_view contact) {
    // Settings values are jsonb; a JSON string keeps quotes/escapes honest.
    co_await pool.query("INSERT INTO settings (key, value) VALUES ('mb_contact', $1::jsonb) "
                        "ON CONFLICT (key) DO UPDATE SET value = EXCLUDED.value",
                        {json::serialize(json::value{std::string{contact}})});
    co_return;
}

net::awaitable<void> write_feed_poll_minutes(db::pool& pool, int minutes) {
    minutes = std::clamp(minutes, 5, 1440);
    co_await pool.query("INSERT INTO settings (key, value) VALUES ('feed_poll_minutes', $1::jsonb) "
                        "ON CONFLICT (key) DO UPDATE SET value = EXCLUDED.value",
                        {std::to_string(minutes)});
    co_return;
}

net::awaitable<void> write_session_ttl_days(db::pool& pool, int days) {
    days = std::clamp(days, 1, 365);
    co_await pool.query("INSERT INTO settings (key, value) VALUES ('session_ttl_days', $1::jsonb) "
                        "ON CONFLICT (key) DO UPDATE SET value = EXCLUDED.value",
                        {std::to_string(days)});
    co_return;
}

net::awaitable<void> write_session_sliding(db::pool& pool, bool sliding) {
    co_await pool.query("INSERT INTO settings (key, value) VALUES ('session_sliding', $1::jsonb) "
                        "ON CONFLICT (key) DO UPDATE SET value = EXCLUDED.value",
                        {sliding ? std::string{"true"} : std::string{"false"}});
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
    auto federated = co_await space_grant_federated_principals(pool, sid);
    auto rows = co_await pool.query(
        "UPDATE spaces SET deleted_at = now() "
        "WHERE id = $1::uuid AND owner_id = $2::uuid AND deleted_at IS NULL RETURNING name",
        {std::string{sid}, actor.id});
    for (const auto& [principal, domain] : federated) {
        co_await fed::outbox_append(
            pool, domain, "space-deleted",
            json::object{{"space_id", std::string{sid}}, {"principal", principal}});
    }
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
        "created_at::text, kind, "
        // RETURNING has no `s` alias, so the groups subselect correlates by
        // parameter instead of kSpaceGroupsSelect.
        "COALESCE((SELECT json_agg(gr.name ORDER BY gr.name)::text FROM grants g "
        "JOIN groups gr ON g.principal_type = 'group' AND gr.id = g.principal_id "
        "WHERE g.space_id = $1::uuid AND g.node_id IS NULL), '[]')",
        {std::string{sid}, std::string{name}});
    if (rows.rows.empty()) {
        throw http::http_error{http::status::not_found, "Space not found"};
    }
    // Federated grantees keep their listing label in sync.
    const space_info renamed = parse_space(rows.rows[0]);
    for (const auto& [principal, domain] : co_await space_grant_federated_principals(pool, sid)) {
        co_await fed::outbox_append(pool, domain, "space-meta",
                                    json::object{{"space_id", std::string{sid}},
                                                 {"space_name", renamed.name},
                                                 {"owner_username", actor.username},
                                                 {"principal", principal}});
    }
    co_return renamed;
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
static net::awaitable<void> release_space_bytes(db::session& tx, std::string_view sid) {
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
    if (res.affected > 0) {
        // audio_meta rows cascade with their nodes; sweep the covers left
        // with no track pointing at them.
        co_await pool.query(
            "DELETE FROM audio_covers c WHERE NOT EXISTS (SELECT 1 FROM "
            "audio_meta m WHERE m.space_id = c.space_id AND m.cover_hash = c.hash)");
    }
    co_return static_cast<std::int64_t>(res.affected);
}

net::awaitable<std::int64_t> purge_expired_notifications(db::pool& pool) {
    // Notifications are transient pointers, not records; a month is plenty.
    auto res = co_await pool.query(
        "DELETE FROM notifications WHERE created_at <= now() - interval '30 days'");
    co_return static_cast<std::int64_t>(res.affected);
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

bool known_space_kind(std::string_view kind) {
    return kind == "files" || kind == "gallery" || kind == "board" || kind == "calendar" ||
           kind == "recipe" || kind == "office" || kind == "contacts" || kind == "notes" ||
           kind == "rss" || kind == "diagrams" || kind == "audio";
}

} // namespace ether::sync
