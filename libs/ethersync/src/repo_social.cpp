// Social graph: friend requests and friendships (local users and federation
// shadows alike — shadows are ordinary users rows), plus the block list that
// moved here from the vault routes. Cross-domain requests and responses ride
// the federation outbox, so offline peers catch up on their next poll.
#include "ether/sync/repo.hpp"
#include "repo_shared.hpp"

#include <ether/http/problem.hpp>
#include <ether/sync/federation.hpp>

#include <boost/json.hpp>

#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ether::sync {

namespace auth = ether::auth;
namespace db = ether::db;
namespace fed = ether::fed;
namespace http = ether::http;
namespace json = boost::json;

namespace {

std::string handle_of(std::string_view username, std::string_view domain) {
    return domain.empty() ? std::string{username}
                          : std::string{username} + "@" + std::string{domain};
}

friend_entry friend_row(const db::row& row) {
    friend_entry out;
    out.user_id = *row.cells[0];
    out.username = *row.cells[1];
    out.domain = row.cells[2].value_or("");
    out.handle = handle_of(out.username, out.domain);
    out.presence = row.cells[3].value_or("");
    return out;
}

friend_request_row request_row(const db::row& row) {
    friend_request_row out;
    out.id = *row.cells[0];
    out.user_id = *row.cells[1];
    out.username = *row.cells[2];
    out.domain = row.cells[3].value_or("");
    out.handle = handle_of(out.username, out.domain);
    out.state = row.cells[4].value_or("pending");
    out.created_at = *row.cells[5];
    return out;
}

json::object friend_payload(std::string_view requester, std::string_view addressee,
                            std::string_view state) {
    json::object out{{"requester", std::string{requester}}, {"addressee", std::string{addressee}}};
    if (!state.empty()) {
        out["state"] = std::string{state};
    }
    return out;
}

} // namespace

net::awaitable<std::vector<friend_entry>> list_friends(db::pool& pool, const auth::user& actor) {
    auto rows = co_await pool.query(
        "SELECT u.id::text, u.username, u.domain, " + presence_sql("u.id") +
            " FROM friendships f "
            "JOIN users u ON u.id = CASE WHEN f.requester = $1::uuid THEN f.addressee "
            "ELSE f.requester END "
            "WHERE (f.requester = $1::uuid OR f.addressee = $1::uuid) AND f.state = 'accepted' "
            "AND NOT u.disabled AND u.deleted_at IS NULL ORDER BY u.username",
        params_of(actor.id));
    std::vector<friend_entry> out;
    for (const auto& row : rows.rows) {
        out.push_back(friend_row(row));
    }
    co_return out;
}

net::awaitable<friend_request_row> send_friend_request(db::pool& pool, const auth::user& actor,
                                                       std::string_view target_id,
                                                       std::string_view target_username,
                                                       std::string_view target_domain,
                                                       std::string_view my_domain) {
    if (target_id == actor.id) {
        throw http::http_error{http::status::bad_request, "Cannot friend yourself"};
    }
    auto existing = co_await pool.query(
        "SELECT state FROM friendships WHERE (requester = $1::uuid AND addressee = $2::uuid) "
        "OR (requester = $2::uuid AND addressee = $1::uuid)",
        params_of(actor.id, std::string{target_id}));
    if (!existing.rows.empty()) {
        const std::string state{*existing.rows[0].cells[0]};
        throw http::http_error{http::status::conflict, "Already connected",
                               state == "accepted" ? "you are already friends"
                                                   : "a friend request is already in flight"};
    }
    if (co_await is_blocked(pool, actor.id, target_id)) {
        throw http::http_error{http::status::forbidden, "Blocked",
                               "a block exists between you and this user"};
    }
    friend_request_row out;
    out.user_id = std::string{target_id};
    out.username = std::string{target_username};
    out.domain = std::string{target_domain};
    out.handle = handle_of(target_username, target_domain);
    out.state = "pending";
    try {
        // A denied request re-opens on re-request; the pre-checks above have
        // already refused the accepted and pending states.
        const auto inserted = co_await pool.query(
            "INSERT INTO friendships (requester, addressee) VALUES ($1::uuid, $2::uuid) "
            "ON CONFLICT (requester, addressee) DO UPDATE SET state = 'pending', "
            "responded_at = NULL, created_at = now() RETURNING id::text, created_at::text",
            params_of(actor.id, std::string{target_id}));
        out.id = *inserted.rows[0].cells[0];
        out.created_at = *inserted.rows[0].cells[1];
    } catch (const db::error& err) {
        if (err.sqlstate() == "23505") {
            throw http::http_error{http::status::conflict, "Already connected",
                                   "a friend request is already in flight"};
        }
        throw;
    }
    if (out.domain.empty()) {
        co_await notify_user(pool, out.user_id, "friend",
                             actor.username + " sent you a friend request", "", "", out.id);
    } else {
        co_await fed::outbox_append(
            pool, out.domain, "friend-request",
            friend_payload(actor.username + "@" + std::string{my_domain}, out.handle, "pending"));
    }
    co_return out;
}

net::awaitable<std::vector<friend_request_row>> list_friend_requests(db::pool& pool,
                                                                     const auth::user& actor) {
    std::vector<friend_request_row> out;
    for (const auto& [sql, direction] :
         {std::pair{"SELECT f.id::text, u.id::text, u.username, u.domain, 'pending', "
                    "f.created_at::text FROM friendships f "
                    "JOIN users u ON u.id = f.requester "
                    "WHERE f.addressee = $1::uuid AND f.state = 'pending' "
                    "AND NOT u.disabled AND u.deleted_at IS NULL ORDER BY f.created_at DESC",
                    "incoming"},
          std::pair{"SELECT f.id::text, u.id::text, u.username, u.domain, f.state, "
                    "f.created_at::text FROM friendships f "
                    "JOIN users u ON u.id = f.addressee "
                    "WHERE f.requester = $1::uuid AND f.state IN ('pending', 'denied') "
                    "AND NOT u.disabled AND u.deleted_at IS NULL ORDER BY f.created_at DESC",
                    "outgoing"}}) {
        auto rows = co_await pool.query(sql, params_of(actor.id));
        for (const auto& row : rows.rows) {
            auto entry = request_row(row);
            entry.direction = direction;
            out.push_back(std::move(entry));
        }
    }
    co_return out;
}

// Loads the pending request addressed to `actor` and returns the requester's
// uuid (the only party allowed to answer is the addressee, i.e. the actor).
net::awaitable<std::string> pending_request_requester(db::pool& pool, const auth::user& actor,
                                                      std::string_view request_id) {
    auto rows =
        co_await pool.query("SELECT requester::text FROM friendships "
                            "WHERE id = $1::uuid AND addressee = $2::uuid AND state = 'pending'",
                            params_of(std::string{request_id}, actor.id));
    if (rows.rows.empty()) {
        throw http::http_error{http::status::not_found, "Request not found",
                               "no pending friend request with that id"};
    }
    co_return *rows.rows[0].cells[0];
}

net::awaitable<std::pair<std::string, std::string>> user_principal_parts(db::pool& pool,
                                                                         std::string_view user_id) {
    auto rows =
        co_await pool.query("SELECT username, COALESCE(domain, '') FROM users WHERE id = $1::uuid",
                            params_of(std::string{user_id}));
    if (rows.rows.empty()) {
        throw http::http_error{http::status::not_found, "Unknown user"};
    }
    co_return std::pair{*rows.rows[0].cells[0], rows.rows[0].cells[1].value_or("")};
}

net::awaitable<void> accept_friend_request(db::pool& pool, const auth::user& actor,
                                           std::string_view request_id,
                                           std::string_view my_domain) {
    const std::string requester = co_await pending_request_requester(pool, actor, request_id);
    co_await pool.query(
        "UPDATE friendships SET state = 'accepted', responded_at = now() WHERE id = $1::uuid",
        params_of(std::string{request_id}));
    // The request's bell row has been answered — clear it.
    co_await pool.query("DELETE FROM notifications WHERE kind = 'friend' AND subject_id = $1 "
                        "AND user_id = $2::uuid",
                        params_of(std::string{request_id}, actor.id));
    // Tell the requester: a local one through notifications, a federated one
    // through their server's ingest of our outbox.
    const auto [username, domain] = co_await user_principal_parts(pool, requester);
    if (domain.empty()) {
        co_await notify_user(pool, requester, "friend",
                             actor.username + " accepted your friend request", "", "", "");
        co_return;
    }
    co_await fed::outbox_append(pool, domain, "friend-response",
                                friend_payload(username + "@" + domain,
                                               actor.username + "@" + std::string{my_domain},
                                               "accepted"));
}

net::awaitable<void> deny_friend_request(db::pool& pool, const auth::user& actor,
                                         std::string_view request_id, std::string_view my_domain) {
    const std::string requester = co_await pending_request_requester(pool, actor, request_id);
    co_await pool.query("UPDATE friendships SET state = 'denied', responded_at = now() "
                        "WHERE id = $1::uuid",
                        params_of(std::string{request_id}));
    co_await pool.query("DELETE FROM notifications WHERE kind = 'friend' AND subject_id = $1 "
                        "AND user_id = $2::uuid",
                        params_of(std::string{request_id}, actor.id));
    // Denials are silent locally; a federated requester's own card reads the
    // state flip from this response event.
    const auto [username, domain] = co_await user_principal_parts(pool, requester);
    if (!domain.empty()) {
        co_await fed::outbox_append(pool, domain, "friend-response",
                                    friend_payload(username + "@" + domain,
                                                   actor.username + "@" + std::string{my_domain},
                                                   "denied"));
    }
}

net::awaitable<void> unfriend(db::pool& pool, const auth::user& actor, std::string_view other_id,
                              std::string_view my_domain) {
    auto rows = co_await pool.query(
        "DELETE FROM friendships WHERE (requester = $1::uuid AND addressee = $2::uuid) "
        "OR (requester = $2::uuid AND addressee = $1::uuid) RETURNING 1",
        params_of(actor.id, std::string{other_id}));
    if (rows.rows.empty()) {
        throw http::http_error{http::status::not_found, "Not friends"};
    }
    const auto [username, domain] = co_await user_principal_parts(pool, other_id);
    if (!domain.empty()) {
        co_await fed::outbox_append(pool, domain, "friend-remove",
                                    friend_payload(actor.username + "@" + std::string{my_domain},
                                                   username + "@" + domain, ""));
    }
}

// ---- group invites ------------------------------------------------------------

namespace {

group_invite_row invite_row(const db::row& row, std::string_view direction) {
    group_invite_row out;
    out.id = *row.cells[0];
    out.group_id = *row.cells[1];
    out.group_name = *row.cells[2];
    out.invitee = *row.cells[3];
    out.inviter = *row.cells[4];
    out.state = *row.cells[5];
    out.direction = std::string{direction};
    out.created_at = *row.cells[6];
    return out;
}

net::awaitable<std::string> require_group_owner(db::pool& pool, const auth::user& actor,
                                                std::string_view gid) {
    auto rows = co_await pool.query("SELECT COALESCE(name, '') FROM groups WHERE id = $1::uuid "
                                    "AND owner_id = $2::uuid",
                                    params_of(std::string{gid}, actor.id));
    if (rows.rows.empty()) {
        throw http::http_error{http::status::forbidden, "Forbidden",
                               "only the group owner can manage invites"};
    }
    co_return *rows.rows[0].cells[0];
}

} // namespace

net::awaitable<group_invite_row> send_group_invite(db::pool& pool, const auth::user& actor,
                                                   std::string_view gid,
                                                   std::string_view invitee_id) {
    const std::string group_name = co_await require_group_owner(pool, actor, gid);
    if (invitee_id == actor.id) {
        throw http::http_error{http::status::bad_request, "Cannot invite yourself"};
    }
    auto invitee =
        co_await pool.query("SELECT username, (domain = '')::int FROM users WHERE id = $1::uuid "
                            "AND NOT disabled AND deleted_at IS NULL",
                            params_of(std::string{invitee_id}));
    if (invitee.rows.empty()) {
        throw http::http_error{http::status::not_found, "Unknown user",
                               "no account with that id exists on this instance"};
    }
    if (*invitee.rows[0].cells[1] != "1") {
        // Federated members cannot use space grants across domains today —
        // there would be nothing for them to approve into.
        throw http::http_error{http::status::bad_request, "Federated user",
                               "group invites work for people on this domain"};
    }
    const std::string invitee_username{*invitee.rows[0].cells[0]};
    auto member = co_await pool.query(
        "SELECT 1 FROM group_members WHERE group_id = $1::uuid AND user_id = $2::uuid",
        params_of(std::string{gid}, std::string{invitee_id}));
    if (!member.rows.empty()) {
        throw http::http_error{http::status::conflict, "Already a member"};
    }
    if (co_await is_blocked(pool, actor.id, invitee_id)) {
        throw http::http_error{http::status::forbidden, "Blocked",
                               "a block exists between you and this user"};
    }
    auto existing = co_await pool.query(
        "SELECT state FROM group_invites WHERE group_id = $1::uuid AND invitee = $2::uuid",
        params_of(std::string{gid}, std::string{invitee_id}));
    if (!existing.rows.empty() && *existing.rows[0].cells[0] == "pending") {
        throw http::http_error{http::status::conflict, "Already invited",
                               "an invite for this person is already in flight"};
    }
    group_invite_row out;
    out.group_id = std::string{gid};
    out.group_name = group_name;
    out.invitee = invitee_username;
    out.inviter = actor.username;
    out.state = "pending";
    out.direction = "outgoing";
    try {
        const auto inserted = co_await pool.query(
            "INSERT INTO group_invites (group_id, invitee, invited_by) "
            "VALUES ($1::uuid, $2::uuid, $3::uuid) "
            "ON CONFLICT (group_id, invitee) DO UPDATE SET "
            "state = 'pending', invited_by = $3::uuid, created_at = now(), responded_at = NULL "
            "RETURNING id::text, created_at::text",
            params_of(std::string{gid}, std::string{invitee_id}, actor.id));
        out.id = *inserted.rows[0].cells[0];
        out.created_at = *inserted.rows[0].cells[1];
    } catch (const db::error& err) {
        if (err.sqlstate() == "23505") {
            throw http::http_error{http::status::conflict, "Already invited",
                                   "an invite for this person is already in flight"};
        }
        throw;
    }
    co_await notify_user(pool, invitee_id, "group",
                         actor.username + " invited you to the group " + group_name, "", "",
                         std::string{gid});
    co_return out;
}

net::awaitable<std::vector<group_invite_row>> list_group_invites(db::pool& pool,
                                                                 const auth::user& actor) {
    std::vector<group_invite_row> out;
    for (const auto& [sql, direction] :
         {std::pair{"SELECT i.id::text, g.id::text, g.name, u.username, inv.username, i.state, "
                    "i.created_at::text FROM group_invites i "
                    "JOIN groups g ON g.id = i.group_id "
                    "JOIN users u ON u.id = i.invitee "
                    "JOIN users inv ON inv.id = i.invited_by "
                    "WHERE i.invitee = $1::uuid AND i.state = 'pending' "
                    "ORDER BY i.created_at DESC",
                    "incoming"},
          std::pair{"SELECT i.id::text, g.id::text, g.name, u.username, inv.username, i.state, "
                    "i.created_at::text FROM group_invites i "
                    "JOIN groups g ON g.id = i.group_id "
                    "JOIN users u ON u.id = i.invitee "
                    "JOIN users inv ON inv.id = i.invited_by "
                    "WHERE g.owner_id = $1::uuid AND i.state IN ('pending', 'denied') "
                    "ORDER BY i.created_at DESC",
                    "outgoing"}}) {
        auto rows = co_await pool.query(sql, params_of(actor.id));
        for (const auto& row : rows.rows) {
            out.push_back(invite_row(row, direction));
        }
    }
    co_return out;
}

net::awaitable<std::vector<group_invite_row>>
list_group_invites_for_group(db::pool& pool, const auth::user& actor, std::string_view gid) {
    co_await require_group_owner(pool, actor, gid);
    auto rows = co_await pool.query(
        "SELECT i.id::text, g.id::text, g.name, u.username, inv.username, i.state, "
        "i.created_at::text FROM group_invites i "
        "JOIN groups g ON g.id = i.group_id "
        "JOIN users u ON u.id = i.invitee "
        "JOIN users inv ON inv.id = i.invited_by "
        "WHERE i.group_id = $1::uuid AND i.state IN ('pending', 'denied') "
        "ORDER BY i.created_at DESC",
        params_of(std::string{gid}));
    std::vector<group_invite_row> out;
    for (const auto& row : rows.rows) {
        out.push_back(invite_row(row, "outgoing"));
    }
    co_return out;
}

// Shared tail of accept/deny: the invite must be pending and addressed to
// the actor. Returns the group id and name for the follow-ups.
net::awaitable<std::pair<std::string, std::string>> pending_invite_group(db::pool& pool,
                                                                         const auth::user& actor,
                                                                         std::string_view invite_id,
                                                                         bool owner_cancels) {
    const std::string actor_check = owner_cancels ? "i.invited_by" : "i.invitee";
    auto rows = co_await pool.query(
        "SELECT g.id::text, g.name FROM group_invites i JOIN groups g ON g.id = i.group_id "
        "WHERE i.id = $1::uuid AND i.state = 'pending' AND " +
            actor_check + " = $2::uuid",
        params_of(std::string{invite_id}, actor.id));
    if (rows.rows.empty()) {
        throw http::http_error{http::status::not_found, "Invite not found",
                               "no pending group invite with that id"};
    }
    co_return std::pair{*rows.rows[0].cells[0], *rows.rows[0].cells[1]};
}

net::awaitable<void> accept_group_invite(db::pool& pool, const auth::user& actor,
                                         std::string_view invite_id) {
    const auto [group_id, group_name] =
        co_await pending_invite_group(pool, actor, invite_id, false);
    // Membership is the accepted state's payoff: the invitee joins, the
    // owner hears about it, the invite row keeps the audit trail.
    co_await pool.query("INSERT INTO group_members (group_id, user_id) VALUES ($1::uuid, $2::uuid) "
                        "ON CONFLICT DO NOTHING",
                        params_of(group_id, actor.id));
    co_await pool.query("UPDATE group_invites SET state = 'accepted', responded_at = now() "
                        "WHERE id = $1::uuid",
                        params_of(std::string{invite_id}));
    auto owner =
        co_await pool.query("SELECT invited_by::text FROM group_invites WHERE id = $1::uuid",
                            params_of(std::string{invite_id}));
    if (!owner.rows.empty()) {
        co_await notify_user(pool, *owner.rows[0].cells[0], "group",
                             actor.username + " joined the group " + group_name, "", "", group_id);
    }
}

net::awaitable<void> deny_group_invite(db::pool& pool, const auth::user& actor,
                                       std::string_view invite_id) {
    const auto [group_id, group_name] =
        co_await pending_invite_group(pool, actor, invite_id, false);
    co_await pool.query("UPDATE group_invites SET state = 'denied', responded_at = now() "
                        "WHERE id = $1::uuid",
                        params_of(std::string{invite_id}));
    co_await pool.query("DELETE FROM notifications WHERE kind = 'group' AND subject_id = $1 "
                        "AND user_id = $2::uuid",
                        params_of(group_id, actor.id));
    (void)group_name;
}

net::awaitable<void> cancel_group_invite(db::pool& pool, const auth::user& actor,
                                         std::string_view invite_id) {
    const auto [group_id, group_name] = co_await pending_invite_group(pool, actor, invite_id, true);
    co_await pool.query("UPDATE group_invites SET state = 'denied', responded_at = now() "
                        "WHERE id = $1::uuid",
                        params_of(std::string{invite_id}));
    (void)group_name;
    (void)group_id;
}

net::awaitable<bool> are_friends(db::pool& pool, std::string_view a, std::string_view b) {
    auto rows = co_await pool.query("SELECT 1 FROM friendships WHERE state = 'accepted' AND "
                                    "((requester = $1::uuid AND addressee = $2::uuid) "
                                    "OR (requester = $2::uuid AND addressee = $1::uuid))",
                                    params_of(std::string{a}, std::string{b}));
    co_return !rows.rows.empty();
}

// Symmetric accepted friendship between two user ids — the gate every
// friends-only surface (contact links, sharing, chats) is measured against.
net::awaitable<std::vector<std::string>> federation_keep_domains(db::pool& pool) {
    auto rows = co_await pool.query(
        "SELECT DISTINCT d FROM ("
        "  SELECT origin_domain AS d FROM conversations WHERE origin_domain <> ''"
        "  UNION SELECT u.domain FROM conversation_members m JOIN users u ON u.id = m.user_id"
        "   WHERE u.domain <> ''"
        "  UNION SELECT u.domain FROM users u WHERE u.domain <> '' AND u.id IN"
        "   (SELECT requester FROM friendships UNION SELECT addressee FROM friendships)"
        "  UNION SELECT u.domain FROM group_members m JOIN users u ON u.id = m.user_id"
        "   WHERE u.domain <> ''"
        "  UNION SELECT DISTINCT origin_domain FROM federation_space_access"
        ") t");
    std::vector<std::string> out;
    for (const auto& row : rows.rows) {
        if (row.cells[0].has_value()) {
            out.push_back(*row.cells[0]);
        }
    }
    co_return out;
}

// ---- blocks (moved from repo_chat.cpp; handle resolution lives in the route)

net::awaitable<std::vector<block_entry>> list_blocks(db::pool& pool, const auth::user& actor) {
    auto rows = co_await pool.query(
        "SELECT b.blocked::text, u.username, u.domain, b.created_at::text FROM user_blocks b "
        "JOIN users u ON u.id = b.blocked WHERE b.blocker = $1::uuid ORDER BY b.created_at DESC",
        params_of(actor.id));
    std::vector<block_entry> out;
    for (const auto& row : rows.rows) {
        out.push_back(block_entry{.user_id = *row.cells[0],
                                  .username = *row.cells[1],
                                  .domain = row.cells[2].value_or(""),
                                  .handle = handle_of(*row.cells[1], row.cells[2].value_or("")),
                                  .created_at = *row.cells[3]});
    }
    co_return out;
}

net::awaitable<block_entry> block_user_by_id(db::pool& pool, const auth::user& actor,
                                             std::string_view target_id) {
    if (target_id == actor.id) {
        throw http::http_error{http::status::bad_request, "Cannot block yourself"};
    }
    auto target =
        co_await pool.query("SELECT username, COALESCE(domain, '') FROM users WHERE id = $1::uuid "
                            "AND NOT disabled AND deleted_at IS NULL",
                            params_of(std::string{target_id}));
    if (target.rows.empty()) {
        throw http::http_error{http::status::not_found, "Unknown user",
                               "no account with that handle exists here"};
    }
    const std::string username{*target.rows[0].cells[0]};
    const std::string domain{target.rows[0].cells[1].value_or("")};
    std::string created_at;
    co_await pool.with_transaction([&](db::session& tx) -> net::awaitable<void> {
        auto inserted = co_await tx.query(
            "INSERT INTO user_blocks (blocker, blocked) VALUES ($1::uuid, $2::uuid) "
            "ON CONFLICT DO NOTHING RETURNING created_at::text",
            params_of(actor.id, std::string{target_id}));
        if (!inserted.rows.empty()) {
            created_at = *inserted.rows[0].cells[0];
        }
        // Remove me from every space the blocked user owns: direct grants…
        co_await tx.query(
            "DELETE FROM grants g USING spaces s "
            "WHERE g.space_id = s.id AND s.owner_id = $1::uuid AND g.principal_type = 'user' "
            "AND g.principal_id = $2::uuid",
            params_of(std::string{target_id}, actor.id));
        // …and groups they own (group grants would keep the access alive).
        co_await tx.query(
            "DELETE FROM group_members m USING groups g "
            "WHERE m.group_id = g.id AND g.owner_id = $1::uuid AND m.user_id = $2::uuid",
            params_of(std::string{target_id}, actor.id));
        // Pending social requests between the pair die with the block: the
        // blocker must not be ambushed by an in-flight invite afterwards.
        co_await tx.query(
            "UPDATE friendships SET state = 'denied', responded_at = now() "
            "WHERE state = 'pending' AND ((requester = $1::uuid AND addressee = $2::uuid) "
            "OR (requester = $2::uuid AND addressee = $1::uuid))",
            params_of(std::string{target_id}, actor.id));
        co_await tx.query(
            "UPDATE group_invites SET state = 'denied', responded_at = now() "
            "WHERE state = 'pending' AND ((invited_by = $1::uuid AND invitee = $2::uuid) "
            "OR (invited_by = $2::uuid AND invitee = $1::uuid))",
            params_of(std::string{target_id}, actor.id));
        // Conversations keep their members: the send path refuses delivery
        // between blocked users, which is the visible effect of the block.
        co_return;
    });
    co_return block_entry{.user_id = std::string{target_id},
                          .username = username,
                          .domain = domain,
                          .handle = handle_of(username, domain),
                          .created_at = created_at};
}

net::awaitable<void> unblock_user(db::pool& pool, const auth::user& actor,
                                  std::string_view user_id) {
    auto rows = co_await pool.query(
        "DELETE FROM user_blocks WHERE blocker = $1::uuid AND blocked = $2::uuid RETURNING 1",
        params_of(actor.id, std::string{user_id}));
    if (rows.rows.empty()) {
        throw http::http_error{http::status::not_found, "Block not found"};
    }
}

} // namespace ether::sync
