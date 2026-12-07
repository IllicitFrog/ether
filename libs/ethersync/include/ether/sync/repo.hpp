#pragma once

#include <boost/asio/awaitable.hpp>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <ether/auth/sessions.hpp>
#include <ether/db/pool.hpp>
#include <ether/store/store.hpp>

namespace ether::sync {

namespace net = boost::asio;

struct space_info {
    std::string id;
    std::string name;
    std::int64_t retention_versions{10};
    std::int64_t seq{0};
    std::string created_at;
};

struct node_info {
    std::string id;
    std::string space_id;
    std::optional<std::string> parent_id;
    std::string name;
    bool is_dir{false};
    std::optional<std::string> current_version_id;
    std::int64_t size{0};
    bool trashed{false};
};

struct manifest_chunk {
    std::string hash_hex;
    std::uint64_t size{0};
    std::uint64_t offset{0};
};

struct commit_request {
    std::optional<std::string> node_id;   // existing file node, or
    std::optional<std::string> parent_id; // ...create under this parent
    std::string name;                     // name for creation
    std::vector<manifest_chunk> chunks;
    std::uint64_t size{0};
    std::optional<std::string> base_version; // optimistic concurrency
};

struct commit_result {
    node_info node;
    std::string version_id;
    bool conflict_copied{false};
};

struct version_info {
    std::string id;
    std::int64_t size{0};
    std::string created_at;
};

struct journal_entry {
    std::int64_t seq{0};
    std::string node_id;
    std::string kind;
    std::string name;
    std::optional<std::string> parent_id;
    std::optional<std::string> version_id;
    bool is_dir{false};
    std::int64_t size{0};
    std::string ts;
};

// Domain operations. Authorization failures, missing entities, name clashes
// and quota breaches throw ether::http::http_error for problem+json rendering.

net::awaitable<space_info> create_space(db::pool& pool, const auth::user& actor,
                                        std::string_view name);
net::awaitable<std::vector<space_info>> list_spaces(db::pool& pool, const auth::user& actor);
net::awaitable<space_info> get_space(db::pool& pool, const auth::user& actor, std::string_view sid);

net::awaitable<node_info> mkdir(db::pool& pool, const auth::user& actor, std::string_view sid,
                                const std::optional<std::string>& parent_id, std::string_view name);
net::awaitable<node_info> get_node(db::pool& pool, const auth::user& actor, std::string_view nid);
net::awaitable<std::vector<node_info>> list_children(db::pool& pool, const auth::user& actor,
                                                     std::string_view sid,
                                                     const std::optional<std::string>& parent_id,
                                                     bool include_trashed);
net::awaitable<node_info> rename_node(db::pool& pool, const auth::user& actor, std::string_view nid,
                                      std::string_view new_name);
net::awaitable<node_info> move_node(db::pool& pool, const auth::user& actor, std::string_view nid,
                                    const std::optional<std::string>& new_parent_id);
net::awaitable<node_info> trash_node(db::pool& pool, const auth::user& actor, std::string_view nid);
net::awaitable<node_info> restore_node(db::pool& pool, const auth::user& actor,
                                       std::string_view nid);

net::awaitable<commit_result> commit(db::pool& pool, store::store& storage, const auth::user& actor,
                                     std::string_view sid, const commit_request& request);
net::awaitable<std::vector<version_info>> list_versions(db::pool& pool, const auth::user& actor,
                                                        std::string_view nid);
net::awaitable<std::vector<std::byte>> node_content(db::pool& pool, store::store& storage,
                                                    const auth::user& actor, std::string_view nid);

net::awaitable<std::vector<journal_entry>> pull_changes(db::pool& pool, const auth::user& actor,
                                                        std::string_view sid, std::int64_t cursor,
                                                        std::int64_t limit);

// Drops versions beyond each space's retention policy (current version is
// always kept) and garbage-collects unreferenced chunks. Returns versions removed.
net::awaitable<std::uint64_t> enforce_retention_all(db::pool& pool, store::store& storage);

} // namespace ether::sync
