// Chat domain: conversations, messages, E2EE key bags. Federated members learn everything
// through the outbox — the apply side mirrors it onto the peer.
#include "ether/sync/repo.hpp"
#include "repo_shared.hpp"

#include <ether/http/problem.hpp>
#include <ether/http/ws_hub.hpp>
#include <ether/sync/federation.hpp>

#include <algorithm>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <boost/json.hpp>

namespace ether::sync {

namespace auth = ether::auth;
namespace db = ether::db;
namespace fed = ether::fed;
namespace http = ether::http;
namespace json = boost::json;

namespace {

// The federation view of a conversation: home rows carry no origin tag (the
// local id IS the origin uuid); a mirror is tagged with the home's domain.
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

// Canonical wire principal for a member row (username, domain): locals are
// addressed with this server's domain on the wire.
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
    // Federated members learn the conversation through the outbox.
    if (!my_domain.empty()) {
        // Members carry their chat public keys: the peer's applier creates shadow identities
        // with them, so the mirror-side member list can wrap for everyone.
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
        " AND m.created_at > COALESCE(cm.last_read_at, to_timestamp(0)))::text, "
        "c.keys_stale::int::text "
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
        // Member display names qualify any domain a row carries.
        auto member_rows = co_await pool.query(
            "SELECT cm.conversation_id::text, u.id::text, "
            "CASE WHEN u.domain = '' THEN u.username::text ELSE "
            "(u.username || '@' || u.domain)::text END AS shown, "
            "COALESCE(cm.last_read_at::text, ''), " +
                presence_sql("u.id") +
                ", (u.call_ready_at IS NOT NULL)::int::text"
                " FROM conversation_members cm JOIN users u ON u.id = cm.user_id "
                "WHERE cm.conversation_id = ANY($1::uuid[]) ORDER BY shown",
            params_of(list));
        for (const auto& row : member_rows.rows) {
            members[*row.cells[0]].push_back(conversation_member_summary{
                .user_id = *row.cells[1],
                .username = *row.cells[2],
                .read_at = *row.cells[3],
                .presence = row.cells[4].value_or(""),
                .call_ready = row.cells[5].value_or("0") == "1",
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
        convo.keys_stale = *row.cells[5] == "1";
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
                                                       std::string_view cid,
                                                       const std::optional<std::string>& before) {
    co_await require_member(pool, actor, cid);
    // Newest 500, fetched DESC and reversed: an ascending LIMIT would serve only
    // the oldest page forever. `before` (a created_at timestamp) pages further back.
    auto rows =
        co_await pool.query("SELECT m.id::text, m.sender_id::text, "
                            "CASE WHEN u.domain = '' THEN u.username::text ELSE "
                            "(u.username || '@' || u.domain)::text END AS shown, "
                            "m.body, m.iv, m.created_at::text, m.key_generation, "
                            "COALESCE(a.id::text, ''), COALESCE(a.name, ''), "
                            "COALESCE(a.mime, ''), COALESCE(a.size::text, '0'), "
                            "COALESCE(a.iv, ''), a.key_generation::text "
                            "FROM messages m JOIN users u ON u.id = m.sender_id "
                            "LEFT JOIN chat_attachments a ON a.id = m.attachment_id "
                            "WHERE m.conversation_id = $1::uuid "
                            "AND ($2::timestamptz IS NULL OR m.created_at < $2::timestamptz) "
                            "ORDER BY m.created_at DESC LIMIT 500",
                            params_of(std::string{cid}, before));
    std::vector<message_row> out;
    for (const auto& row : rows.rows) {
        std::optional<int> attachment_era;
        if (row.cells[12].has_value()) {
            attachment_era = std::stoi(*row.cells[12]);
        }
        out.push_back(message_row{.id = *row.cells[0],
                                  .sender_id = *row.cells[1],
                                  .sender_username = *row.cells[2],
                                  .body = *row.cells[3],
                                  .iv = *row.cells[4],
                                  .created_at = *row.cells[5],
                                  .key_generation = std::stoi(*row.cells[6]),
                                  .attachment_id = *row.cells[7],
                                  .attachment_name = *row.cells[8],
                                  .attachment_mime = *row.cells[9],
                                  .attachment_size = std::stoll(*row.cells[10]),
                                  .attachment_iv = *row.cells[11],
                                  .attachment_key_generation = attachment_era});
    }
    std::reverse(out.begin(), out.end());
    co_return out;
}

// One attachment per message: the client seals the bytes under the
// conversation's current era key and uploads the opaque ciphertext first;
// the send then claims it. Server caps bound the base64, not the plaintext.
constexpr std::size_t kMaxChatAttachmentBase64 = 12 * 1024 * 1024; // ~8 MiB plain
// The AES-GCM tag both clients append; the size column reports payload bytes,
// so it comes off the decoded length.
constexpr std::size_t kChatTagBytes = 16;

std::size_t decoded_payload_size(std::string_view data_b64) {
    std::size_t decoded = data_b64.size() / 4 * 3;
    if (data_b64.size() >= 1 && data_b64.ends_with('=')) {
        decoded -= 1;
    }
    if (data_b64.size() >= 2 && data_b64[data_b64.size() - 2] == '=') {
        decoded -= 1;
    }
    return decoded > kChatTagBytes ? decoded - kChatTagBytes : 0;
}

net::awaitable<std::string> send_chat_attachment(db::pool& pool, const auth::user& actor,
                                                 std::string_view cid, std::string_view name,
                                                 std::string_view mime, std::string_view iv,
                                                 std::string_view data,
                                                 std::optional<int> key_generation) {
    co_await require_member(pool, actor, cid);
    if (data.empty() || data.size() > kMaxChatAttachmentBase64 || iv.empty() || iv.size() > 64) {
        throw http::http_error{http::status::payload_too_large, "Attachment too large",
                               "attachments hold up to 8 MiB of encrypted payload"};
    }
    if (mime.empty() || mime.size() > 120 || name.size() > 200) {
        throw http::http_error{http::status::bad_request, "Invalid attachment metadata"};
    }
    std::optional<std::string> era_param;
    if (key_generation.has_value()) {
        era_param = std::to_string(*key_generation);
    }
    auto rows = co_await pool.query(
        "INSERT INTO chat_attachments (conversation_id, sender_id, name, mime, size, iv, data, "
        "key_generation) VALUES ($1::uuid, $2::uuid, $3, $4, $5, $6, $7, $8) RETURNING id::text",
        params_of(std::string{cid}, actor.id, std::string{name}, std::string{mime},
                  std::to_string(decoded_payload_size(data)), std::string{iv}, std::string{data},
                  std::move(era_param)));
    co_return *rows.rows[0].cells[0];
}

net::awaitable<chat_attachment_data> get_chat_attachment(db::pool& pool, const auth::user& actor,
                                                         std::string_view aid) {
    auto rows = co_await pool.query(
        "SELECT conversation_id::text, name, mime, iv, data FROM chat_attachments "
        "WHERE id = $1::uuid",
        params_of(std::string{aid}));
    if (rows.rows.empty()) {
        throw http::http_error{http::status::not_found, "Not found"};
    }
    const auto& c = rows.rows[0].cells;
    const std::string attachment_cid = *c[0];
    co_await require_member(pool, actor, attachment_cid);
    co_return chat_attachment_data{.conversation_id = attachment_cid,
                                   .name = c[1].value_or(""),
                                   .mime = c[2].value_or(""),
                                   .iv = c[3].value_or(""),
                                   .data = c[4].value_or("")};
}

net::awaitable<message_row> send_message(db::pool& pool, const auth::user& actor,
                                         std::string_view cid, std::string_view blob,
                                         std::string_view iv, std::optional<int> key_generation,
                                         std::string_view my_domain,
                                         std::string_view attachment_id) {
    co_await require_member(pool, actor, cid);
    // Client-side sealed bodies: base64 ciphertext of up to 8 KiB plaintext.
    if (blob.empty() || blob.size() > 16 * 1024 || iv.empty() || iv.size() > 64) {
        throw http::http_error{http::status::bad_request, "Invalid message",
                               "blob must be 1..16384 characters with a 1..64 character iv"};
    }
    // Sends must carry the conversation's CURRENT era — a cut era would be unreadable forever;
    // the row lock serializes against key writes, which READ COMMITTED alone would not do.
    const std::string blob_text{blob};
    const std::string iv_text{iv};
    int era = 0;
    std::string message_id;
    std::string created_at;
    std::vector<std::string> recipient_ids;
    std::optional<std::string> attachment_param;
    std::string attachment_name_text;
    std::string attachment_mime_text;
    std::string attachment_size_text;
    std::string attachment_iv_text;
    std::optional<std::string> attachment_era_text;
    co_await pool.with_transaction([&](db::session& tx) -> net::awaitable<void> {
        co_await tx.query("SELECT id FROM conversations WHERE id = $1::uuid FOR UPDATE",
                          params_of(std::string{cid}));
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
        // One blocked-pair check over all other members, shadows included;
        // bells go to locals only — a shadow's server writes its own bell.
        auto member_rows = co_await tx.query(
            "SELECT m.user_id::text, (u.domain = '')::int::text FROM conversation_members m "
            "JOIN users u ON u.id = m.user_id WHERE m.conversation_id = $1::uuid",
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
            if (*row.cells[1] == "1") {
                recipient_ids.push_back(*row.cells[0]);
            }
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
        // An attachment must be this conversation's, uploaded by the sender,
        // and unclaimed: three 400s here beat a silently broken message.
        if (!attachment_id.empty()) {
            attachment_param = std::string{attachment_id};
        }
        if (attachment_param.has_value()) {
            const auto owned =
                co_await tx.query("SELECT name, mime, iv, size, key_generation FROM "
                                  "chat_attachments c "
                                  "WHERE c.id = $1::uuid "
                                  "AND c.conversation_id = $2::uuid AND c.sender_id = $3::uuid "
                                  "AND NOT EXISTS (SELECT 1 FROM messages m "
                                  "WHERE m.attachment_id = c.id) FOR UPDATE OF c",
                                  params_of(*attachment_param, std::string{cid}, actor.id));
            if (owned.rows.empty()) {
                throw http::http_error{http::status::bad_request, "Unknown attachment",
                                       "attachment_id does not match this conversation"};
            }
            const auto& owned_cells = owned.rows[0].cells;
            // A chat-key replace cut every prior era: a sealed-under-cut-era
            // attachment can never decrypt, so refuse now — NULL-era stays accepted.
            if (owned_cells[4].has_value() && std::stoi(*owned_cells[4]) != era) {
                throw http::http_error{http::status::bad_request, "Wrong key era",
                                       "attachment sealed under a different key era"};
            }
            attachment_name_text = owned_cells[0].value_or("");
            attachment_mime_text = owned_cells[1].value_or("");
            attachment_iv_text = owned_cells[2].value_or("");
            attachment_size_text = owned_cells[3].value_or("0");
            attachment_era_text = owned_cells[4];
        }
        auto rows = co_await tx.query(
            "INSERT INTO messages (conversation_id, sender_id, body, iv, key_generation, "
            "attachment_id) VALUES ($1::uuid, $2::uuid, $3, $4, $5, $6::uuid) "
            "RETURNING id::text, created_at::text",
            params_of(std::string{cid}, actor.id, blob_text, iv_text, std::to_string(era),
                      attachment_param));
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
    co_return message_row{
        .id = message_id,
        .sender_id = actor.id,
        .sender_username = actor.username,
        .body = blob_text,
        .iv = iv_text,
        .created_at = created_at,
        .key_generation = era,
        .attachment_id = attachment_param.value_or(""),
        .attachment_name = attachment_name_text,
        .attachment_mime = attachment_mime_text,
        .attachment_size = attachment_size_text.empty() ? 0 : std::stoll(attachment_size_text),
        .attachment_iv = attachment_iv_text,
        .attachment_key_generation = attachment_era_text.has_value()
                                         ? std::optional<int>{std::stoi(*attachment_era_text)}
                                         : std::nullopt};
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
    const auto convo = !my_domain.empty() ? co_await fed_lookup(pool, cid) : std::nullopt;
    auto rows = co_await pool.query(
        "DELETE FROM conversation_members WHERE conversation_id = $1::uuid AND user_id = $2::uuid "
        "RETURNING 1",
        params_of(std::string{cid}, actor.id));
    if (rows.rows.empty()) {
        throw http::http_error{http::status::not_found, "Conversation not found"};
    }
    // The leaver's wraps go with them; the era itself is flagged stale for
    // the next key-holding session to rotate (the server cannot mint keys).
    co_await pool.query(
        "DELETE FROM conversation_keys WHERE conversation_id = $1::uuid AND user_id = $2::uuid",
        params_of(std::string{cid}, actor.id));
    co_await pool.query("UPDATE conversations SET keys_stale = true WHERE id = $1::uuid",
                        params_of(std::string{cid}));
    if (convo.has_value()) {
        // A mirror-side leave must reach the conversation's home: it owns membership, and
        // refusing the leave would strand the user in a group nobody could remove them from.
        const json::object payload{
            {"origin_uuid", convo->origin_uuid},
            {"principal", fed_principal(actor.username, "", my_domain)},
            {"action", "remove"},
        };
        for (const auto& domain : co_await fed_destinations(pool, *convo)) {
            co_await fed::outbox_append(pool, domain, "membership", payload);
        }
    }
    // The last member out deletes the conversation — a mirror keeps its row,
    // because the home still exists and owns that fact.
    if (!convo.has_value() || convo->home_domain.empty()) {
        co_await pool.query(
            "DELETE FROM conversations c WHERE c.id = $1::uuid "
            "AND NOT EXISTS (SELECT 1 FROM conversation_members m WHERE m.conversation_id = c.id)",
            params_of(std::string{cid}));
    }
    co_return;
}

// pg_notify payloads cap at 8000 bytes; a sealed SDP with trickle ICE keeps
// individual signals well under that at 6 KiB of base64.
constexpr std::size_t kMaxCallSignalBase64 = 6 * 1024;

// The targets are interpolated into a Postgres uuid[] array literal: a
// non-UUID would 500 the route, and commas or braces could bend the literal.
bool is_uuid(std::string_view text) {
    if (text.size() != 36 || text[8] != '-' || text[13] != '-' || text[18] != '-' ||
        text[23] != '-') {
        return false;
    }
    for (std::size_t i = 0; i < text.size(); i += 1) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            continue;
        }
        const char c = text[i];
        const bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        if (!hex) {
            return false;
        }
    }
    return true;
}

net::awaitable<call_signal_report> relay_call_signal(db::pool& pool, const auth::user& actor,
                                                     std::string_view cid, std::string_view blob,
                                                     std::string_view iv,
                                                     const std::vector<std::string>& targets,
                                                     std::string_view my_domain,
                                                     http::ws_hub* hub) {
    co_await require_member(pool, actor, cid);
    if (blob.empty() || blob.size() > kMaxCallSignalBase64 || iv.empty() || iv.size() > 64) {
        throw http::http_error{http::status::bad_request, "Invalid signal",
                               "call signals carry up to 6 KiB of sealed payload"};
    }
    if (targets.empty() || targets.size() > 64) {
        throw http::http_error{http::status::bad_request, "Invalid targets",
                               "a call signal names 1..64 targets"};
    }
    // The relay stays inside the conversation: targets must be current
    // members, or the endpoint would ring arbitrary users through a cid the
    // caller merely belongs to.
    std::string ids;
    for (const auto& target : targets) {
        if (!is_uuid(target)) {
            throw http::http_error{http::status::bad_request, "Invalid targets",
                                   "targets must be user ids"};
        }
        if (!ids.empty()) {
            ids += ',';
        }
        ids += target;
    }
    auto rows = co_await pool.query(
        "SELECT u.id::text, u.username, u.domain FROM conversation_members m "
        "JOIN users u ON u.id = m.user_id "
        "WHERE m.conversation_id = $1::uuid AND u.id = ANY($2::uuid[]) AND u.id <> $3::uuid",
        params_of(std::string{cid}, "{" + ids + "}", actor.id));
    call_signal_report report;
    if (rows.rows.empty()) {
        co_return report; // nothing to ring (self-only targets): not an error
    }
    const json::object envelope{{"call", json::object{{"cid", std::string{cid}},
                                                      {"from", actor.id},
                                                      {"blob", std::string{blob}},
                                                      {"iv", std::string{iv}}}}};
    const std::string frame = json::serialize(envelope);
    // Remote targets group by domain; the payload carries wire principals so
    // each mirror resolves its own citizens.
    std::map<std::string, json::array> remote;
    for (const auto& row : rows.rows) {
        const std::string domain = row.cells[2].value_or("");
        if (domain.empty()) {
            // Rings ride the user's call channel, which only call-capable
            // sockets (tray, phone) subscribe to — a live web session is
            // never woken by a ring it cannot answer.
            co_await pool.query("SELECT pg_notify('ether_journal', $1)",
                                {"call:" + *row.cells[0] + ":" + frame});
            if (hub != nullptr &&
                hub->any_capable({"user:" + std::string{*row.cells[0]} + ":calls"})) {
                report.delivered.push_back(*row.cells[0]);
            } else {
                report.offline.push_back(*row.cells[0]);
            }
        } else {
            // Federated targets ship to their home server regardless: whether
            // a capable client is connected there is the mirror's knowledge.
            report.delivered.push_back(*row.cells[0]);
            remote[domain].push_back(json::string{fed_principal(*row.cells[1], domain, my_domain)});
        }
    }
    bool has_remote = false;
    if (!remote.empty()) {
        const auto convo = co_await fed_lookup(pool, cid);
        if (convo.has_value()) {
            has_remote = true;
            for (const auto& [domain, principals] : remote) {
                co_await fed::outbox_append(
                    pool, domain, "call-signal",
                    json::object{{"origin_uuid", convo->origin_uuid},
                                 {"sender", fed_principal(actor.username, "", my_domain)},
                                 {"blob", std::string{blob}},
                                 {"iv", std::string{iv}},
                                 {"to", principals}});
            }
        }
    }
    report.federated = has_remote;
    co_return report;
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
    auto inserted =
        co_await pool.query("INSERT INTO conversation_members (conversation_id, user_id) "
                            "VALUES ($1::uuid, $2::uuid) ON CONFLICT DO NOTHING RETURNING 1",
                            params_of(std::string{cid}, std::string{user_id}));
    // A genuinely new member must never receive wraps covering history: flag
    // the eras for rotation. Re-adding an existing member is a no-op.
    if (!inserted.rows.empty()) {
        co_await pool.query("UPDATE conversations SET keys_stale = true WHERE id = $1::uuid",
                            params_of(std::string{cid}));
    }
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
            // Same row lock the send path takes: an era write and a send
            // under the outgoing era must not interleave.
            co_await tx.query("SELECT id FROM conversations WHERE id = $1::uuid FOR UPDATE",
                              params_of(std::string{cid}));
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
            // Bags must map 1:1 onto the current members — a partial write
            // would lock the excluded out of the new era.
            auto member_rows = co_await tx.query(
                "SELECT user_id::text FROM conversation_members WHERE conversation_id = $1::uuid",
                params_of(std::string{cid}));
            if (member_rows.rows.size() != bags.size()) {
                throw http::http_error{
                    http::status::bad_request, "Invalid coverage",
                    "key bags must cover every current conversation member exactly once"};
            }
            const auto covered = [&bags](const std::string& member_id) {
                for (const auto& [user_id, bag] : bags) {
                    if (user_id == member_id) {
                        return true;
                    }
                }
                return false;
            };
            for (const auto& [user_id, bag] : bags) {
                if (bag.user_id != user_id || bag.blob.empty() || bag.blob.size() > 4096 ||
                    bag.iv.empty() || bag.iv.size() > 64 || !covered(user_id)) {
                    throw http::http_error{
                        http::status::bad_request, "Invalid coverage",
                        "key bags must cover every current conversation member exactly once"};
                }
            }
            for (const auto& row : member_rows.rows) {
                if (!covered(*row.cells[0])) {
                    throw http::http_error{
                        http::status::bad_request, "Invalid coverage",
                        "key bags must cover every current conversation member exactly once"};
                }
            }
            // A fresh era is the rotation the stale flag asked for.
            co_await tx.query("UPDATE conversations SET keys_stale = false WHERE id = $1::uuid",
                              params_of(std::string{cid}));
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

net::awaitable<std::int64_t>
prune_federation_shadows(db::pool& pool, const std::vector<std::string>& keep_domains) {
    // Bind kept domains as a text array ('' = local is always kept); quotes and backslashes
    // are escaped because a raw brace or quote would corrupt the array parse.
    std::string kept = "{";
    for (std::size_t i = 0; i < keep_domains.size(); ++i) {
        if (i > 0) {
            kept += ',';
        }
        kept += '"';
        for (const char c : keep_domains[i]) {
            if (c == '"' || c == '\\') {
                kept += '\\';
            }
            kept += c;
        }
        kept += '"';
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
