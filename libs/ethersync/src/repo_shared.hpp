#pragma once

// Internal plumbing shared by the repo_* translation units. This header is
// implementation-private (it lives in src/); the public contract stays in
// ether/sync/repo.hpp, which is unchanged by the split.

#include "ether/sync/repo.hpp"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ether::sync {

// Query-parameter packer: repo functions pass heterogeneous strings/optionals
// to pool.query, and every call site packs them the same way.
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
inline constexpr const char* kNotifyGate = R"(
    ($2 <> 'message' OR EXISTS (SELECT 1 FROM users WHERE id = $1::uuid AND chat_notify))
    AND ($2 <> 'board' OR EXISTS (SELECT 1 FROM space_notify
         WHERE user_id = $1::uuid AND space_id::text = $6)))";

inline constexpr const char* kNotifyGateUsers = R"(
    ($2 <> 'message' OR EXISTS (SELECT 1 FROM users WHERE id = u::uuid AND chat_notify))
    AND ($2 <> 'board' OR EXISTS (SELECT 1 FROM space_notify n
         WHERE n.user_id = u::uuid AND n.space_id::text = $6)))";

net::awaitable<void> notify_user(ether::db::pool& pool, std::string_view user_id,
                                 std::string_view kind, std::string_view title,
                                 std::string_view body, std::string_view link,
                                 std::string_view subject_id = "");

// Batched fan-out: one INSERT for all recipients instead of a round trip
// each. Ids are uuid strings, so the array literal needs no escaping.
net::awaitable<void> notify_users(ether::db::pool& pool, const std::vector<std::string>& user_ids,
                                  std::string_view kind, std::string_view title,
                                  std::string_view body, std::string_view link,
                                  std::string_view subject_id = "");

void validate_name(std::string_view name);

// Path parameters are spliced into $n::uuid casts; a non-uuid reaches
// Postgres as a cast error and surfaces as a 500. Validate once, cheaply.
void require_uuid(std::string_view id);

// Booleans are cast to int: PG18 renders bool::text as true/false, older
// versions as t/f — ::int is stable everywhere.
inline constexpr const char* kNodeSelect =
    "SELECT n.id::text, n.space_id::text, n.parent_id::text, n.name, n.is_dir::int, "
    "n.current_version_id::text, COALESCE((SELECT size FROM versions WHERE id = "
    "n.current_version_id), 0)::text, (n.deleted_at IS NOT NULL)::int, n.created_at::text "
    "FROM nodes n ";

// Names of the groups the whole space is granted to, as a json array. The
// sidebar files a space under its groups instead of the owner's own list;
// folder-scoped grants don't file. Needs the outer row aliased `spaces s`.
inline constexpr const char* kSpaceGroupsSelect =
    "COALESCE((SELECT json_agg(gr.name ORDER BY gr.name)::text FROM grants g "
    "JOIN groups gr ON g.principal_type = 'group' AND gr.id = g.principal_id "
    "WHERE g.space_id = s.id AND g.node_id IS NULL), '[]')";

space_info parse_space(const ether::db::row& row);
node_info parse_node(const ether::db::row& row);
net::awaitable<node_info> fetch_node(ether::db::pool& pool, std::string_view nid);
net::awaitable<bool> under_trashed_ancestor(ether::db::pool& pool, const node_info& node);

// The elevated-rights gate, spelled once: space owners and instance admins
// run the board/calendar/recipe management endpoints.
bool can_manage(access_role role, const auth::user& actor);

// True when some live version of a viewable node references the chunk — the
// gate behind GET/HEAD /api/v1/chunks/{hash}; unscoped it is a who-holds oracle.
net::awaitable<bool> readable_chunk(ether::db::pool& pool, const std::string& actor_id,
                                    const std::string& hash_hex);

// True iff EVERY hash is staged by this user or readable via a grant — the
// possession gate for client-supplied commit/restore manifests (no size checks).
net::awaitable<bool> may_reference_chunks(ether::db::pool& pool, const std::string& actor_id,
                                          const std::vector<std::string>& hash_hexes);

// Stages hashes as possessed by the user (chunk_uploads, migration 067) and
// prunes. Every flow storing bytes outside the ingest routes must call it too.
net::awaitable<void> record_chunk_uploads(ether::db::pool& pool, const std::string& user_id,
                                          const std::vector<std::string>& hash_hexes);

} // namespace ether::sync
