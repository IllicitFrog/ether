// Chat domain: conversations, messages, E2EE key bags, blocks and the
// federation fan-out that mirrors conversations to paired servers.
#include "ether/sync/repo.hpp"
#include "repo_shared.hpp"

#include <ether/http/problem.hpp>

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <ether/sync/federation.hpp>

#include <boost/json.hpp>

namespace ether::sync {

namespace auth = ether::auth;
namespace db = ether::db;
namespace http = ether::http;
namespace json = boost::json;

namespace {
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
net::awaitable<std::vector<std::string>> fed_destinations(db::pool& pool, const fed_convo& convo) {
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
    co_return out;
}

} // namespace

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
        // Reuse the existing DM between these two users. Exactly two members:
        // a grown group (kind stays 'dm') holding both users is not their DM,
        // and reusing it would fold a private chat into a group.
        if (member_ids.size() == 1) {
            auto rows = co_await pool.query(
                "SELECT c.id::text FROM conversations c "
                "JOIN conversation_members a ON a.conversation_id = c.id AND a.user_id = $1::uuid "
                "JOIN conversation_members b ON b.conversation_id = c.id AND b.user_id = $2::uuid "
                "WHERE c.kind = 'dm' AND (SELECT count(*) FROM conversation_members m "
                "WHERE m.conversation_id = c.id) = 2",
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

net::awaitable<std::vector<conversation_summary>>
list_conversations(db::pool& pool, const auth::user& actor,
                   const std::optional<std::string>& only_id) {
    auto rows = co_await pool.query(
        "SELECT c.id::text, c.kind, c.title, "
        // Bodies are opaque ciphertext: the list carries the timestamp only,
        // never a preview.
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
        convo.last_at = *row.cells[3];
        convo.unread = std::stoll(*row.cells[4]);
        convo.members = members[convo.id];
        out.push_back(std::move(convo));
    }
    co_return out;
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
    // current era. Era check, blocked-pair check and insert share one
    // transaction: a concurrent era write cannot slip between them, and a
    // blocked sender's message must not survive their 403.
    const std::string blob_text{blob};
    const std::string iv_text{iv};
    int era = 0;
    std::string message_id;
    std::string created_at;
    std::vector<std::string> recipient_ids;
    co_await pool.with_transaction([&](db::session& tx) -> net::awaitable<void> {
        auto era_rows = co_await tx.query("SELECT MAX(generation) FROM conversation_keys "
                                          "WHERE conversation_id = $1::uuid",
                                          params_of(std::string{cid}));
        // No bags at all means no current era: an untagged send would land on
        // a vacuous era 0 nothing can ever unwrap (a sealed-on-arrival
        // message), so it is refused instead.
        if (!era_rows.rows[0].cells[0].has_value()) {
            throw http::http_error{http::status::bad_request, "No key era",
                                   "the conversation has no key bags; write an era first"};
        }
        const int current_era = std::stoi(*era_rows.rows[0].cells[0]);
        era = key_generation.value_or(current_era);
        if (era != current_era) {
            throw http::http_error{http::status::bad_request, "Unknown key era",
                                   "key_generation must be the conversation's current era"};
        }
        // One blocked-pair check across all other members instead of
        // per-member round trips in the chat hot path.
        auto member_rows = co_await tx.query(
            "SELECT user_id::text FROM conversation_members WHERE conversation_id = $1::uuid",
            params_of(std::string{cid}));
        recipient_ids.reserve(member_rows.rows.size());
        std::string others;
        for (const auto& row : member_rows.rows) {
            if (*row.cells[0] == actor.id) {
                continue;
            }
            if (!others.empty()) {
                others += ',';
            }
            others += *row.cells[0];
            recipient_ids.push_back(*row.cells[0]);
        }
        if (!others.empty()) {
            auto blocked =
                co_await tx.query("SELECT 1 FROM user_blocks WHERE (blocker = $1::uuid AND blocked "
                                  "= ANY($2::uuid[])) "
                                  "OR (blocker = ANY($2::uuid[]) AND blocked = $1::uuid)",
                                  params_of(actor.id, "{" + others + "}"));
            if (!blocked.rows.empty()) {
                throw http::http_error{http::status::forbidden, "Blocked",
                                       "you cannot message this user"};
            }
        }
        auto rows = co_await tx.query(
            "INSERT INTO messages (conversation_id, sender_id, body, iv, key_generation) "
            "VALUES ($1::uuid, $2::uuid, $3, $4, $5) RETURNING id::text, created_at::text",
            params_of(std::string{cid}, actor.id, blob_text, iv_text, std::to_string(era)));
        message_id = *rows.rows[0].cells[0];
        created_at = *rows.rows[0].cells[1];
        co_return;
    });
    co_await pool.query("UPDATE conversation_members SET last_read_at = now() "
                        "WHERE conversation_id = $1::uuid AND user_id = $2::uuid",
                        params_of(std::string{cid}, actor.id));
    if (!recipient_ids.empty()) {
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
            for (const auto& domain : co_await fed_destinations(pool, *convo)) {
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
            for (const auto& domain : co_await fed_destinations(pool, *convo)) {
                co_await fed::outbox_append(pool, domain, "receipt", payload);
            }
        }
    }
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
            for (const auto& domain : co_await fed_destinations(pool, *convo)) {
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
                                             std::string_view cid, std::string_view user_id,
                                             std::string_view my_domain) {
    if (!my_domain.empty()) {
        if (const auto convo = co_await fed_lookup(pool, cid);
            convo.has_value() && !convo->home_domain.empty()) {
            // The home owns membership; a mirror-side add would desync it.
            throw http::http_error{http::status::bad_request, "Managed elsewhere",
                                   "membership is managed by the conversation's home server"};
        }
    }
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
    const auto inserted =
        co_await pool.query("INSERT INTO conversation_members (conversation_id, user_id) "
                            "VALUES ($1::uuid, $2::uuid) ON CONFLICT DO NOTHING RETURNING 1",
                            params_of(std::string{cid}, std::string{user_id}));
    // The other side learns the new member through the outbox (their era
    // wraps ride the keys endpoint, which fans out per remote bag).
    if (!inserted.rows.empty() && !my_domain.empty()) {
        if (const auto convo = co_await fed_lookup(pool, cid); convo.has_value()) {
            auto principal_rows =
                co_await pool.query("SELECT username, domain FROM users WHERE id = $1::uuid",
                                    params_of(std::string{user_id}));
            if (!principal_rows.rows.empty()) {
                const json::object payload{
                    {"origin_uuid", convo->origin_uuid},
                    {"principal", fed_principal(*principal_rows.rows[0].cells[0],
                                                *principal_rows.rows[0].cells[1], my_domain)},
                    {"action", "add"},
                };
                for (const auto& domain : co_await fed_destinations(pool, *convo)) {
                    co_await fed::outbox_append(pool, domain, "membership", payload);
                }
            }
        }
    }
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
    // The wrapper's public key rides on the bag (snapshot at write time): a
    // member must be able to unwrap eras whose wrapper has since left the
    // conversation or lost their account — only that stored key opens them.
    auto rows = co_await pool.query(
        "SELECT user_id::text, COALESCE(wrapped_by::text, ''), COALESCE(wrapped_by_key, ''), "
        "blob, iv, generation FROM conversation_keys "
        "WHERE conversation_id = $1::uuid ORDER BY generation, user_id",
        params_of(std::string{cid}));
    std::vector<key_bag> out;
    for (const auto& row : rows.rows) {
        const auto& c = row.cells;
        out.push_back(key_bag{.user_id = *c[0],
                              .wrapped_by = *c[1],
                              .wrapped_by_key = *c[2],
                              .blob = *c[3],
                              .iv = *c[4],
                              .generation = std::stoi(*c[5])});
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
    // The actor's current public key is snapshotted onto every bag: unwrap
    // must keep working after they leave (membership gone) or lose their
    // account (identity row gone).
    auto my_key_rows = co_await pool.query(
        "SELECT COALESCE(public_key, '') FROM chat_identities WHERE user_id = $1::uuid",
        {actor.id});
    const std::string my_key = my_key_rows.rows.empty() || !my_key_rows.rows[0].cells[0].has_value()
                                   ? ""
                                   : *my_key_rows.rows[0].cells[0];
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
                co_await tx.query(
                    "INSERT INTO conversation_keys "
                    "(conversation_id, user_id, wrapped_by, wrapped_by_key, blob, iv, generation) "
                    "VALUES ($1::uuid, $2::uuid, $3::uuid, $4, $5, $6, $7)",
                    params_of(std::string{cid}, user_id, actor.id, my_key, bag.blob, bag.iv,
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

} // namespace ether::sync
