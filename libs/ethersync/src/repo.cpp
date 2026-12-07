#include "ether/sync/repo.hpp"

#include <algorithm>
#include <chrono>
#include <format>
#include <stdexcept>

#include <ether/http/problem.hpp>

namespace ether::sync {

namespace http = ether::http;
namespace auth = ether::auth;
namespace db = ether::db;
namespace store = ether::store;

namespace {

void validate_name(std::string_view name) {
    if (name.empty() || name.size() > 255 || name.find('/') != std::string_view::npos ||
        name == "." || name == "..") {
        throw http::http_error{http::status::bad_request, "Invalid name",
                               "1..255 characters, no '/', not '.' or '..'"};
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
    co_await tx.exec("SELECT pg_notify('ether_journal', '" + space_id + ":" +
                     *res.rows[0].cells[0] + "')");
}

space_info parse_space(const db::row& row) {
    space_info info;
    info.id = *row.cells[0];
    info.name = *row.cells[1];
    info.retention_versions = std::stoll(*row.cells[2]);
    info.seq = row.cells[3]->empty() ? 0 : std::stoll(*row.cells[3]);
    info.created_at = *row.cells[4];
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
    return info;
}

// Booleans are cast to int: PG18 renders bool::text as true/false, older
// versions as t/f — ::int is stable everywhere.
constexpr const char* kNodeSelect =
    "SELECT n.id::text, n.space_id::text, n.parent_id::text, n.name, n.is_dir::int, "
    "n.current_version_id::text, COALESCE((SELECT size FROM versions WHERE id = "
    "n.current_version_id), 0)::text, (n.deleted_at IS NOT NULL)::int "
    "FROM nodes n ";

net::awaitable<node_info> fetch_node(db::pool& pool, std::string_view nid) {
    auto rows =
        co_await pool.query(std::string{kNodeSelect} + "WHERE n.id = $1::uuid", {std::string{nid}});
    if (rows.rows.empty()) {
        throw http::http_error{http::status::not_found, "Node not found"};
    }
    co_return parse_node(rows.rows[0]);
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
                                        std::string_view name) {
    validate_name(name);
    space_info created;
    co_await pool.with_transaction([&](db::session& tx) -> net::awaitable<void> {
        auto rows = co_await tx.query(
            "INSERT INTO spaces (owner_id, name) VALUES ($1::uuid, $2) "
            "RETURNING id::text, name, retention_versions::text, '0'::text, created_at::text",
            {actor.id, std::string{name}});
        created = parse_space(rows.rows[0]);
        co_return;
    });
    co_return created;
}

net::awaitable<std::vector<space_info>> list_spaces(db::pool& pool, const auth::user& actor) {
    auto rows = co_await pool.query(
        "SELECT s.id::text, s.name, s.retention_versions::text, "
        "(SELECT COALESCE(MAX(seq), 0) FROM journal WHERE space_id = s.id)::text, "
        "s.created_at::text FROM spaces s WHERE s.owner_id = $1::uuid ORDER BY s.created_at",
        {actor.id});
    std::vector<space_info> out;
    for (const auto& row : rows.rows) {
        out.push_back(parse_space(row));
    }
    co_return out;
}

net::awaitable<space_info> get_space(db::pool& pool, const auth::user& actor,
                                     std::string_view sid) {
    auto rows = co_await pool.query(
        "SELECT s.id::text, s.name, s.retention_versions::text, "
        "(SELECT COALESCE(MAX(seq), 0) FROM journal WHERE space_id = s.id)::text, "
        "s.created_at::text FROM spaces s WHERE s.id = $1::uuid AND s.owner_id = $2::uuid",
        {std::string{sid}, actor.id});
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
    co_await pool.with_transaction([&](db::session& tx) -> net::awaitable<void> {
        co_await tx.query("SELECT pg_advisory_xact_lock(hashtextextended($1, 0))",
                          {std::string{sid}});
        auto owner =
            co_await tx.query("SELECT 1 FROM spaces WHERE id = $1::uuid AND owner_id = $2::uuid",
                              {std::string{sid}, actor.id});
        if (owner.rows.empty()) {
            throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
        }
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
    auto owner =
        co_await pool.query("SELECT 1 FROM spaces WHERE id = $1::uuid AND owner_id = $2::uuid",
                            {node.space_id, actor.id});
    if (owner.rows.empty()) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    co_return node;
}

net::awaitable<std::vector<node_info>> list_children(db::pool& pool, const auth::user& actor,
                                                     std::string_view sid,
                                                     const std::optional<std::string>& parent_id,
                                                     bool include_trashed) {
    auto owner =
        co_await pool.query("SELECT 1 FROM spaces WHERE id = $1::uuid AND owner_id = $2::uuid",
                            {std::string{sid}, actor.id});
    if (owner.rows.empty()) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    const std::string sql = include_trashed
                                ? std::string{kNodeSelect} +
                                      "WHERE n.space_id = $1::uuid AND n.parent_id IS NOT "
                                      "DISTINCT FROM $2::uuid ORDER BY n.name"
                                : std::string{kNodeSelect} +
                                      "WHERE n.space_id = $1::uuid AND n.deleted_at IS NULL AND "
                                      "n.parent_id IS NOT DISTINCT FROM $2::uuid ORDER BY n.name";
    auto rows = co_await pool.query(sql, {std::string{sid}, parent_id});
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
    if (new_parent_id.has_value()) {
        // reject cycles: walk up from the new parent, the node must not appear
        std::optional<std::string> cursor = new_parent_id;
        while (cursor.has_value()) {
            if (*cursor == node.id) {
                throw http::http_error{http::status::bad_request, "Invalid move",
                                       "cannot move a node into its own subtree"};
            }
            auto up = co_await pool.query("SELECT parent_id::text FROM nodes WHERE id = $1::uuid",
                                          {*cursor});
            cursor = up.rows.empty() ? std::nullopt : up.rows[0].cells[0];
        }
    }
    co_await pool.with_transaction([&](db::session& tx) -> net::awaitable<void> {
        co_await tx.query("SELECT pg_advisory_xact_lock(hashtextextended($1, 0))", {node.space_id});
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

net::awaitable<node_info> trash_node(db::pool& pool, const auth::user& actor,
                                     std::string_view nid) {
    node_info node = co_await fetch_node(pool, nid);
    if (node.trashed) {
        throw http::http_error{http::status::conflict, "Already trashed"};
    }
    co_await pool.with_transaction([&](db::session& tx) -> net::awaitable<void> {
        co_await tx.query("SELECT pg_advisory_xact_lock(hashtextextended($1, 0))", {node.space_id});
        auto res = co_await tx.query(
            "UPDATE nodes SET deleted_at = now() WHERE id = $1::uuid AND deleted_at IS NULL",
            {node.id});
        if (res.affected != 1) {
            throw http::http_error{http::status::conflict, "Already trashed"};
        }
        co_await tx.query("UPDATE users SET used_bytes = used_bytes - $1 WHERE id = $2::uuid",
                          {std::to_string(node.size), actor.id});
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
        co_await tx.query("UPDATE users SET used_bytes = used_bytes + $1 WHERE id = $2::uuid",
                          {std::to_string(node.size), actor.id});
        co_await journal_append(tx, node.space_id, node.id, "restored", node.name, node.parent_id,
                                node.current_version_id, node.is_dir, node.size, actor.id);
        co_return;
    });
    node.trashed = false;
    co_return node;
}

net::awaitable<commit_result> commit(db::pool& pool, store::store& storage, const auth::user& actor,
                                     std::string_view sid, const commit_request& request) {
    if (request.chunks.empty() || request.size == 0) {
        throw http::http_error{http::status::bad_request, "Empty commit",
                               "a file version needs at least one chunk"};
    }
    std::uint64_t offset_check = 0;
    for (const auto& chunk : request.chunks) {
        if (chunk.hash_hex.size() != 64 || chunk.offset != offset_check || chunk.size == 0) {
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
    }
    {
        auto owner =
            co_await pool.query("SELECT 1 FROM spaces WHERE id = $1::uuid AND owner_id = $2::uuid",
                                {space_id, actor.id});
        if (owner.rows.empty()) {
            throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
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
            if (current.trashed) {
                throw http::http_error{http::status::conflict, "Node is trashed",
                                       "restore it before committing"};
            }
            parent_id = current.parent_id;
            old_version = current.current_version_id;
            old_size = current.size;
            result.node = current;

            if (request.base_version.has_value() && old_version != request.base_version &&
                old_version.has_value()) {
                const std::string copy_name = request.name.empty()
                                                  ? current.name + conflict_suffix()
                                                  : request.name + conflict_suffix();
                auto copy = co_await tx.query(
                    "INSERT INTO nodes (space_id, parent_id, name, is_dir, current_version_id) "
                    "VALUES ($1::uuid, $2::uuid, $3, false, $4::uuid) RETURNING id::text",
                    {space_id, parent_id, copy_name, old_version});
                co_await journal_append(tx, space_id, *copy.rows[0].cells[0], "committed",
                                        copy_name, parent_id, old_version, false, old_size,
                                        actor.id);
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
            }
        }

        auto quota = co_await tx.query("SELECT quota_bytes::text, used_bytes::text FROM users "
                                       "WHERE id = $1::uuid",
                                       {actor.id});
        const std::int64_t quota_bytes = std::stoll(*quota.rows[0].cells[0]);
        const std::int64_t used = std::stoll(*quota.rows[0].cells[1]);
        if (quota_bytes > 0 &&
            used + static_cast<std::int64_t>(request.size) - old_size > quota_bytes) {
            throw http::http_error{http::status::payload_too_large, "Quota exceeded",
                                   "commit would exceed the storage quota"};
        }

        for (const auto& chunk : request.chunks) {
            auto known = co_await tx.query("SELECT 1 FROM chunks WHERE hash = decode($1, 'hex')",
                                           {chunk.hash_hex});
            if (known.rows.empty()) {
                throw http::http_error{http::status::precondition_failed, "Unknown chunk",
                                       "upload chunk " + chunk.hash_hex.substr(0, 12) +
                                           " before committing"};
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

        for (std::size_t i = 0; i < request.chunks.size(); ++i) {
            co_await tx.query(
                "INSERT INTO chunk_refs (version_id, chunk_id, idx, plain_offset, size) VALUES "
                "($1::uuid, decode($2, 'hex'), $3, $4, $5)",
                {version_id, request.chunks[i].hash_hex, std::to_string(i),
                 std::to_string(request.chunks[i].offset), std::to_string(request.chunks[i].size)});
            co_await tx.query(
                "UPDATE chunks SET refcount = refcount + 1 WHERE hash = decode($1, 'hex')",
                {request.chunks[i].hash_hex});
        }

        co_await tx.query(
            "UPDATE users SET used_bytes = used_bytes + $1 WHERE id = $2::uuid",
            {std::to_string(static_cast<std::int64_t>(request.size) - old_size), actor.id});

        co_await journal_append(tx, space_id, result.node.id, "committed", result.node.name,
                                parent_id, version_id, false,
                                static_cast<std::int64_t>(request.size), actor.id);
        result.version_id = version_id;
        result.node.current_version_id = version_id;
        result.node.size = static_cast<std::int64_t>(request.size);
        co_return;
    });
    (void)storage;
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
    if (node.is_dir || !node.current_version_id.has_value()) {
        throw http::http_error{http::status::conflict, "No content",
                               "directories and empty nodes have no content"};
    }
    auto rows = co_await pool.query(
        "SELECT encode(chunk_id, 'hex') FROM chunk_refs WHERE version_id = $1::uuid ORDER BY idx",
        {*node.current_version_id});
    std::vector<std::byte> out;
    out.reserve(static_cast<std::size_t>(node.size));
    for (const auto& row : rows.rows) {
        auto chunk = co_await storage.get(*row.cells[0]);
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

} // namespace ether::sync
