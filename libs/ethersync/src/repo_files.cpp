// Files domain: the node tree, commits and versions, trash, retention,
// content and the journal-based sync feed.
#include "ether/sync/repo.hpp"
#include "repo_shared.hpp"

#include <ether/http/problem.hpp>

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <chrono>
#include <format>
#include <limits>
#include <stdexcept>

namespace ether::sync {

namespace auth = ether::auth;
namespace db = ether::db;
namespace http = ether::http;

namespace {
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

std::string conflict_suffix() {
    const auto now = std::chrono::system_clock::now();
    const std::time_t time = std::chrono::system_clock::to_time_t(now);
    std::tm tm{};
    localtime_r(&time, &tm);
    return std::format(" (conflicted copy {:04}-{:02}-{:02})", tm.tm_year + 1900, tm.tm_mon + 1,
                       tm.tm_mday);
}
} // namespace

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
        std::string{"SELECT s.id::text, s.name, s.retention_versions::text, "} +
            "(SELECT COALESCE(MAX(seq), 0) FROM journal WHERE space_id = s.id)::text, "
            "s.created_at::text, s.kind, " +
            std::string{kSpaceGroupsSelect} + " FROM spaces s WHERE s.id = $1::uuid",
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
static net::awaitable<std::int64_t> subtree_version_bytes(db::session& tx, const std::string& nid) {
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
    if (billing.rows.empty()) {
        throw http::http_error{http::status::not_found, "Space not found"};
    }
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
    if (billing.rows.empty()) {
        throw http::http_error{http::status::not_found, "Space not found"};
    }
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
                                      const auth::user& actor, std::string_view nid, bool run_gc) {
    node_info node = co_await fetch_node(pool, nid);
    if (!node.trashed) {
        throw http::http_error{http::status::conflict, "Node is not trashed",
                               "trash the item first, then delete it forever"};
    }
    if ((co_await role_on_node(pool, actor, node)) < access_role::editor) {
        throw http::http_error{http::status::forbidden, "Forbidden", "editor access is required"};
    }
    // Billing was already settled when the node was trashed; descendants and
    // dependent rows (versions, journal, shares, photo/audio meta) cascade.
    co_await pool.with_transaction([&](db::session& tx) -> net::awaitable<void> {
        auto res = co_await tx.query(
            "DELETE FROM nodes WHERE id = $1::uuid AND deleted_at IS NOT NULL", {node.id});
        if (res.affected != 1) {
            throw http::http_error{http::status::conflict, "Node is not trashed"};
        }
        // audio_meta rows just cascaded; drop covers nothing references.
        co_await tx.query("DELETE FROM audio_covers c WHERE NOT EXISTS (SELECT 1 FROM audio_meta m "
                          "WHERE m.space_id = c.space_id AND m.cover_hash = c.hash)");
        co_await journal_append(tx, node.space_id, node.id, "purged", node.name, node.parent_id,
                                node.current_version_id, node.is_dir, node.size, actor.id);
        co_return;
    });
    // Bulk purge defers this to its caller: one gc pass after the loop beats
    // a full pass per deleted node.
    if (run_gc) {
        co_await storage.gc();
    }
    co_return;
}

net::awaitable<bulk_trash_result> restore_trashed_bulk(db::pool& pool, const auth::user& actor,
                                                       const std::vector<std::string>& ids) {
    bulk_trash_result out;
    for (const auto& id : ids) {
        try {
            (void)co_await restore_node(pool, actor, id);
            out.ok += 1;
        } catch (const std::exception& err) {
            out.failed.push_back({id, err.what()});
        }
    }
    co_return out;
}

net::awaitable<bulk_trash_result> purge_trashed_bulk(db::pool& pool, store::store& storage,
                                                     const auth::user& actor,
                                                     const std::vector<std::string>& ids) {
    bulk_trash_result out;
    for (const auto& id : ids) {
        try {
            co_await hard_delete_node(pool, storage, actor, id, false);
            out.ok += 1;
        } catch (const std::exception& err) {
            out.failed.push_back({id, err.what()});
        }
    }
    co_await storage.gc();
    co_return out;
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
    if (billing.rows.empty()) {
        throw http::http_error{http::status::not_found, "Space not found"};
    }
    const std::string billing_id = *billing.rows[0].cells[0];

    // Possession gate: a hash that merely leaked (another tenant's manifest, a
    // shared log) must not be referenced — the commit would expose foreign content.
    {
        std::vector<std::string> hashes;
        hashes.reserve(request.chunks.size());
        for (const auto& chunk : request.chunks) {
            hashes.push_back(chunk.hash_hex);
        }
        if (!(co_await may_reference_chunks(pool, actor.id, hashes))) {
            throw http::http_error{http::status::precondition_failed, "Unknown chunk",
                                   "upload all chunks before committing"};
        }
    }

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
        // Table-qualified: a bare seq would bind to the seq::text output
        // alias and sort lexicographically, skipping pages of the journal.
        "ORDER BY journal.seq LIMIT $3::bigint",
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
            // One batched decrement over the version's chunk_refs (mirror of commit's
            // bump): it must land BEFORE the delete whose cascade drops the refs.
            co_await pool.query(
                "UPDATE chunks c SET refcount = c.refcount - sub.n FROM "
                "(SELECT chunk_id, count(*) AS n FROM chunk_refs WHERE version_id = $1::uuid "
                "GROUP BY chunk_id) sub WHERE c.hash = sub.chunk_id",
                {vid});
            co_await pool.query("DELETE FROM versions WHERE id = $1::uuid", {vid});
            ++removed;
        }
    }
    // Thumbnail rows are keyed by version id and only die with it; sweep
    // anything left behind by pruning, hard deletes or space deletes.
    co_await pool.query("DELETE FROM photo_thumbnails WHERE NOT EXISTS "
                        "(SELECT 1 FROM versions v WHERE v.id = photo_thumbnails.version_id)");
    co_await storage.gc();
    co_return removed;
}

} // namespace ether::sync
