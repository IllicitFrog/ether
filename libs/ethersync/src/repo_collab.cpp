// Collaboration domain: grants, groups, shared-with-me and the two-phase
// space-ownership transfer (offer, then accept).
#include "ether/sync/repo.hpp"
#include "repo_shared.hpp"

#include <ether/http/problem.hpp>
#include <ether/sync/federation.hpp>

#include <boost/json.hpp>

#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

namespace ether::sync {

namespace auth = ether::auth;
namespace db = ether::db;
namespace fed = ether::fed;
namespace http = ether::http;
namespace json = boost::json;

namespace {
namespace {

constexpr const char* kGrantSelect =
    "SELECT g.id::text, g.space_id::text, g.node_id::text, g.principal_type, "
    "g.principal_id::text, "
    "CASE WHEN g.principal_type = 'user' THEN"
    "  (SELECT CASE WHEN domain = '' THEN username ELSE username || '@' || domain END "
    "   FROM users WHERE id = g.principal_id)"
    "ELSE (SELECT name FROM groups WHERE id = g.principal_id) END, "
    "g.role, g.created_at::text, COALESCE(g.granted_by::text, '') FROM grants g ";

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
    grant.granted_by = *row.cells[8];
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

// Seeing the space (owner, or a grant — direct or via a group) is the bar
// for the grant-read paths and for a member re-sharing with their groups.
net::awaitable<void> require_space_access(db::pool& pool, const auth::user& actor,
                                          const std::string& space_id) {
    if ((co_await role_on_space(pool, actor, space_id)) < access_role::viewer) {
        throw http::http_error{http::status::forbidden, "Forbidden", "you cannot see this space"};
    }
    co_return;
}

// Space grants for federated principals ride the outbox: the grantee's home learns the space
// and lists it under Shared with me. One event per federated principal (groups fan out).
net::awaitable<void> emit_grant_events(db::pool& pool, std::string_view kind, std::string_view sid,
                                       std::string_view space_name, std::string_view space_kind,
                                       std::string_view owner, std::string_view role,
                                       std::string_view group_name) {
    auto principals = co_await space_grant_federated_principals(pool, sid);
    for (const auto& [principal, domain] : principals) {
        json::object payload{{"space_id", std::string{sid}},
                             {"space_name", std::string{space_name}},
                             {"space_kind", std::string{space_kind}},
                             {"owner_username", std::string{owner}},
                             {"principal", principal}};
        if (kind == "grant") {
            payload["role"] = std::string{role};
            if (!group_name.empty()) {
                payload["group_name"] = std::string{group_name};
            }
        }
        co_await fed::outbox_append(pool, domain, kind, payload);
    }
}

// Group changes must retire the federated listings the group carried:
// delete_group drops its grants outright, and removing a member drops the
// grants that member reached through the group. Without revocation events
// the remote Shared-with-me rows linger until an unrelated event refreshes
// them. Collected BEFORE the grants vanish, emitted after they do.
net::awaitable<std::vector<std::tuple<std::string, std::string, std::string>>>
collect_group_revocations(db::pool& pool, std::string_view gid, std::string_view uid = {}) {
    const std::string member_filter = uid.empty() ? "" : " AND u.id = $2::uuid";
    auto rows = co_await pool.query(
        "SELECT g.space_id::text, u.username || '@' || u.domain, u.domain "
        "FROM grants g "
        "JOIN group_members m ON m.group_id = g.principal_id AND g.principal_type = 'group' "
        "JOIN users u ON u.id = m.user_id "
        "WHERE g.principal_type = 'group' AND g.principal_id = $1::uuid AND u.domain <> ''" +
            member_filter,
        uid.empty() ? params_of(std::string{gid}) : params_of(std::string{gid}, std::string{uid}));
    std::vector<std::tuple<std::string, std::string, std::string>> out;
    for (const auto& row : rows.rows) {
        out.emplace_back(*row.cells[0], *row.cells[1], *row.cells[2]);
    }
    co_return out;
}

net::awaitable<void>
emit_group_revocations(db::pool& pool,
                       const std::vector<std::tuple<std::string, std::string, std::string>>& all) {
    for (const auto& [space_id, principal, domain] : all) {
        json::object payload{{"space_id", space_id}, {"principal", principal}};
        co_await fed::outbox_append(pool, domain, "grant-revoked", payload);
    }
}
} // namespace
} // namespace

net::awaitable<std::vector<std::pair<std::string, std::string>>>
space_grant_federated_principals(db::pool& pool, std::string_view sid) {
    auto rows = co_await pool.query(
        "SELECT u.username || '@' || u.domain, u.domain FROM grants g "
        "JOIN users u ON u.id = g.principal_id "
        "WHERE g.space_id = $1::uuid AND g.principal_type = 'user' AND u.domain <> '' "
        "UNION "
        "SELECT u.username || '@' || u.domain, u.domain FROM grants g "
        "JOIN group_members m ON m.group_id = g.principal_id AND g.principal_type = 'group' "
        "JOIN users u ON u.id = m.user_id "
        "WHERE g.space_id = $1::uuid AND u.domain <> ''",
        params_of(std::string{sid}));
    std::vector<std::pair<std::string, std::string>> out;
    for (const auto& row : rows.rows) {
        out.emplace_back(*row.cells[0], *row.cells[1]);
    }
    co_return out;
}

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
    // Cross-server space sharing rides admin-paired peers only: a TOFU social pin carries
    // chat and friendships, never spaces. The gate covers user and group grants alike.
    if (std::string_view{principal_type} == "user") {
        auto fed_user =
            co_await pool.query("SELECT domain FROM users WHERE id = $1::uuid AND domain <> ''",
                                params_of(std::string{principal_id}));
        if (!fed_user.rows.empty()) {
            const std::string domain{*fed_user.rows[0].cells[0]};
            auto paired = co_await pool.query(
                "SELECT 1 FROM federation_peers WHERE domain = $1 AND mode = 'paired'",
                params_of(domain));
            if (paired.rows.empty()) {
                throw http::http_error{
                    http::status::forbidden, "Server not paired",
                    "chat and friendships work across " + domain +
                        ", but sharing spaces needs your admin to pair with it first"};
            }
        }
    } else if (std::string_view{principal_type} == "group") {
        auto fed_members = co_await pool.query(
            "SELECT DISTINCT u.domain FROM group_members m JOIN users u ON u.id = m.user_id "
            "WHERE m.group_id = $1::uuid AND u.domain <> '' "
            "AND NOT EXISTS (SELECT 1 FROM federation_peers p "
            "WHERE p.domain = u.domain AND p.mode = 'paired')",
            params_of(std::string{principal_id}));
        if (!fed_members.rows.empty()) {
            throw http::http_error{http::status::forbidden, "Server not paired",
                                   "the group has a member on " + *fed_members.rows[0].cells[0] +
                                       " — sharing spaces there needs an admin pairing first"};
        }
    }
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
    grant.granted_by = actor.id;
    grant.created_at = *inserted.rows[0].cells[1];
    // Notify the grantee(s): "cory shared Pictures with you".
    {
        auto space_row = co_await pool.query(
            "SELECT s.name, s.kind, (SELECT username FROM users WHERE id = s.owner_id) "
            "FROM spaces s WHERE s.id = $1::uuid",
            {std::string{space_id}});
        const std::string space_name =
            space_row.rows.empty() ? std::string{"a space"} : *space_row.rows[0].cells[0];
        const std::string space_kind =
            space_row.rows.empty() ? std::string{"files"} : *space_row.rows[0].cells[1];
        const std::string space_owner =
            space_row.rows.empty() ? actor.username : *space_row.rows[0].cells[2];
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
                // The sharer is often a member too (the owner always is): a
                // bell about your own share is noise, not news.
                if (*row.cells[0] != actor.id) {
                    member_ids.emplace_back(*row.cells[0]);
                }
            }
            co_await notify_users(pool, member_ids, "space",
                                  actor.username + " shared " + space_name + " with your group",
                                  "role: " + std::string{role}, link, grant.space_id);
        }
        // Grants for federated principals ride the outbox: the grantee's home lists the space
        // and proxies access to this origin, which enforces the grant live.
        co_await emit_grant_events(pool, "grant", space_id, space_name, space_kind, space_owner,
                                   role,
                                   grant.principal_type == "group" ? grant.principal_name : "");
    }
    co_return grant;
}

// Resolves the space (direct id or via a node) — the shared prologue of the
// grant entry points. The authority gate lives with each caller: user grants
// stay owner-only, group grants open to members.
net::awaitable<std::string> grant_space_target(db::pool& pool,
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
    const std::string space_id = co_await grant_space_target(pool, node_id, sid);

    std::string principal_id;
    std::string principal_name;
    if (principal_type == "user") {
        // Sharing a space with an individual stays with the owner: a grantee
        // re-sharing to users would hand out access they were never given.
        co_await require_space_owner(pool, actor, space_id);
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
        // A group member knows the group's people, so they may extend a space
        // they can already see to it — a stake on both sides: access to the
        // space, and a place in the group. A non-owner cannot share above
        // their own role.
        const access_role mine = co_await role_on_space(pool, actor, space_id);
        if (mine < access_role::viewer) {
            throw http::http_error{http::status::forbidden, "Forbidden",
                                   "you cannot see this space"};
        }
        auto group = co_await pool.query(
            "SELECT name, (owner_id = $2::uuid)::int, EXISTS (SELECT 1 FROM group_members m "
            "WHERE m.group_id = g.id AND m.user_id = $2::uuid)::int FROM groups g "
            "WHERE g.id = $1::uuid",
            params_of(std::string{principal}, actor.id));
        if (group.rows.empty()) {
            throw http::http_error{http::status::not_found, "Unknown group"};
        }
        const bool owns_group = *group.rows[0].cells[1] == "1";
        const bool in_group = *group.rows[0].cells[2] == "1";
        if (!owns_group && !in_group) {
            throw http::http_error{http::status::forbidden, "Forbidden",
                                   "you are not part of that group"};
        }
        if (role == "editor" && mine < access_role::editor) {
            throw http::http_error{http::status::forbidden, "Forbidden",
                                   "you can only share with your own role"};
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
    const std::string space_id = co_await grant_space_target(pool, node_id, sid);
    co_await require_space_owner(pool, actor, space_id);
    if (!looks_like_uuid(user_id) || user_id == actor.id) {
        throw http::http_error{http::status::bad_request, "Redundant grant",
                               "user_id must be another user's id"};
    }
    // Display name: bare for local accounts, qualified if a domain ever
    // carried one (legacy rows).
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
    co_await require_space_access(pool, actor, node.space_id);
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
    co_await require_space_access(pool, actor, std::string{sid});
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
    auto rows =
        co_await pool.query("SELECT space_id::text, principal_type, principal_id::text, "
                            "COALESCE(granted_by::text, '') FROM grants WHERE id = $1::uuid",
                            {std::string{id}});
    if (rows.rows.empty()) {
        throw http::http_error{http::status::not_found, "Grant not found"};
    }
    const std::string space_id = *rows.rows[0].cells[0];
    const std::string ptype = *rows.rows[0].cells[1];
    const std::string pid = *rows.rows[0].cells[2];
    const std::string granted_by = *rows.rows[0].cells[3];

    // The space owner revokes any grant; a direct grantee can remove
    // themselves; whoever created a share (a member re-sharing with their
    // own group) can undo it. Group shares are otherwise left by removing
    // yourself from the group.
    if ((co_await role_on_space(pool, actor, space_id)) >= access_role::owner ||
        (ptype == "user" && pid == actor.id) || granted_by == actor.id) {
        // Federated principals covered by this grant lose their listing.
        std::vector<std::pair<std::string, std::string>> fed_principals;
        if (ptype == "user") {
            auto fed = co_await pool.query("SELECT username || '@' || domain, domain FROM users "
                                           "WHERE id = $1::uuid AND domain <> ''",
                                           {pid});
            for (const auto& row : fed.rows) {
                fed_principals.emplace_back(*row.cells[0], *row.cells[1]);
            }
        } else {
            auto fed = co_await pool.query(
                "SELECT u.username || '@' || u.domain, u.domain FROM group_members m "
                "JOIN users u ON u.id = m.user_id WHERE m.group_id = $1::uuid AND u.domain <> ''",
                {pid});
            for (const auto& row : fed.rows) {
                fed_principals.emplace_back(*row.cells[0], *row.cells[1]);
            }
        }
        co_await pool.query("DELETE FROM grants WHERE id = $1::uuid", {std::string{id}});
        for (const auto& [principal, domain] : fed_principals) {
            co_await fed::outbox_append(
                pool, domain, "grant-revoked",
                json::object{{"space_id", space_id}, {"principal", principal}});
        }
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
        "WHERE s.deleted_at IS NULL AND s.owner_id <> $1::uuid AND ("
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
    // Spaces shared from federated origins: the access registry rides the
    // grant outbox, and the origin enforces the live grant per request.
    auto remote = co_await pool.query(
        "SELECT origin_space_id::text, space_name, role, owner_username, space_kind "
        "FROM federation_space_access WHERE user_id = $1::uuid ORDER BY space_name",
        {actor.id});
    for (const auto& row : remote.rows) {
        shared_entry entry;
        entry.space_id = *row.cells[0];
        entry.space_name = *row.cells[1];
        entry.node_id = std::nullopt;
        entry.node_name = "";
        entry.is_dir = false;
        entry.size = 0;
        entry.role = *row.cells[2];
        entry.owner_username = *row.cells[3];
        entry.space_kind = row.cells[4].value_or("files");
        entry.grant_id = "";
        entry.group_name = std::nullopt;
        entry.notify = false;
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
    // The owner is a member like anyone else: shares made through the group
    // must reach them (see 049's backfill for groups created before this).
    co_await pool.query("INSERT INTO group_members (group_id, user_id) VALUES ($1::uuid, $2::uuid)",
                        {group.id, actor.id});
    co_return group;
}

net::awaitable<std::vector<group_info>> list_groups(db::pool& pool, const auth::user& actor) {
    auto rows = co_await pool.query(
        "SELECT g.id::text, g.name, (g.owner_id = $1::uuid)::int, "
        "(SELECT count(*) FROM group_members m WHERE m.group_id = g.id "
        "AND m.user_id <> g.owner_id)::text, "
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
    const auto revocations = co_await collect_group_revocations(pool, gid);
    co_await pool.with_transaction([&](db::session& tx) -> net::awaitable<void> {
        co_await tx.query(
            "DELETE FROM grants WHERE principal_type = 'group' AND principal_id = $1::uuid",
            {std::string{gid}});
        co_await tx.query("DELETE FROM groups WHERE id = $1::uuid", {std::string{gid}});
        co_return;
    });
    co_await emit_group_revocations(pool, revocations);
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

namespace {
net::awaitable<void> audit_event(db::pool& pool, const auth::user& actor, std::string_view action,
                                 std::string_view target, const std::string& detail_json) {
    co_await pool.query(
        "INSERT INTO audit_log (actor_id, actor, action, target, detail) "
        "VALUES ($1::uuid, $2, $3, $4, $5::jsonb)",
        params_of(actor.id, actor.username, std::string{action}, std::string{target}, detail_json));
}
} // namespace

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

// Accepts any active users row. Returns the display name: bare for local
// accounts, qualified if a domain ever carried one (legacy rows).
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
    // The owner's membership row IS their share of the group's access — it
    // cannot be dropped, only handed over with the group itself.
    auto owner = co_await pool.query("SELECT (owner_id = $2::uuid)::int FROM groups "
                                     "WHERE id = $1::uuid",
                                     params_of(std::string{gid}, std::string{uid}));
    if (!owner.rows.empty() && *owner.rows[0].cells[0] == "1") {
        throw http::http_error{http::status::bad_request, "Owner cannot leave",
                               "transfer the group to leave it"};
    }
    // The departed member loses every grant the group carried: collect the
    // federated listings while the membership still exists, then retire them
    // after the delete.
    const auto revocations = co_await collect_group_revocations(pool, gid, uid);
    co_await pool.query(
        "DELETE FROM group_members WHERE group_id = $1::uuid AND user_id = $2::uuid",
        {std::string{gid}, std::string{uid}});
    co_await emit_group_revocations(pool, revocations);
    co_return;
}

} // namespace ether::sync
