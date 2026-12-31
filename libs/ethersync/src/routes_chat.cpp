#include "routes_detail.hpp"

#include <algorithm>
#include <array>
#include <boost/json.hpp>
#include <boost/url.hpp>
#include <optional>
#include <string>

#include <spdlog/spdlog.h>

#include <ether/auth/http.hpp>
#include <ether/auth/password.hpp>
#include <ether/content/hash.hpp>
#include <ether/http/json.hpp>
#include <ether/http/problem.hpp>
#include <ether/image/image.hpp>
#include <ether/sync/repo.hpp>
#include <ether/sync/scraper.hpp>

namespace ether::sync {

void wire_chat_routes(http::router& routes, db::pool& pool, fed::instance* fed, http::ws_hub* hub) {

    // ---- private messages -------------------------------------------------------

    const auto convo_json = [](const conversation_summary& c) {
        json::array members;
        for (const auto& member : c.members) {
            members.push_back(json::object{{"id", member.user_id},
                                           {"username", member.username},
                                           {"read_at", member.read_at},
                                           {"presence", member.presence},
                                           {"call_ready", member.call_ready}});
        }
        return json::object{{"id", c.id},
                            {"kind", c.kind},
                            {"title", c.title},
                            {"last_at", c.last_at},
                            {"unread", c.unread},
                            {"keys_stale", c.keys_stale},
                            {"members", std::move(members)}};
    };

    // The history and the send response carry the same attachment block; a
    // null era marks legacy rows uploaded before eras were recorded.
    const auto attachment_json = [](const message_row& m) {
        return json::object{
            {"id", m.attachment_id},
            {"name", m.attachment_name},
            {"mime", m.attachment_mime},
            {"size", json::value{m.attachment_size}},
            {"iv", m.attachment_iv},
            {"attachment_key_generation", m.attachment_key_generation.has_value()
                                              ? json::value{*m.attachment_key_generation}
                                              : json::value{}}};
    };

    routes.add(
        http::verb::get, "/api/v1/messages",
        [&pool, convo_json](const request& req, const params&) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            json::array out;
            for (const auto& convo : co_await list_conversations(pool, actor)) {
                out.push_back(convo_json(convo));
            }
            co_return http::make_json(http::status::ok, out);
        });

    routes.add(http::verb::post, "/api/v1/messages",
               [&pool, fed, convo_json](const request& req,
                                        const params&) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   std::vector<std::string> member_ids;
                   if (const auto* value = body.if_contains("member_ids");
                       value != nullptr && value->is_array()) {
                       for (const auto& id : value->as_array()) {
                           if (id.is_string()) {
                               member_ids.push_back(std::string{id.as_string()});
                           }
                       }
                   }
                   if (member_ids.empty()) {
                       co_return http::make_problem(http::status::bad_request, "Invalid request",
                                                    "member_ids must list at least one user");
                   }
                   std::string title;
                   if (const auto* value = body.if_contains("title");
                       value != nullptr && value->is_string()) {
                       title = std::string{value->get_string()};
                   }
                   bool existing = false;
                   const auto convo =
                       co_await create_conversation(pool, actor, member_ids, title, &existing,
                                                    fed != nullptr ? fed->domain() : std::string{});
                   co_return http::make_json(existing ? http::status::ok : http::status::created,
                                             convo_json(convo));
               });

    routes.add(http::verb::get, "/api/v1/messages/{cid}",
               [&pool, attachment_json](const request& req,
                                        const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   // `before` reaches the query as a timestamptz param: a garbage
                   // cursor would 500 on the cast — shape check keeps it a clean 400.
                   std::optional<std::string> before;
                   if (const auto value = query_param(req, "before"); value.has_value()) {
                       const bool shaped =
                           !value->empty() && value->size() <= 40 &&
                           value->find_first_not_of("0123456789-:.+TZ ") == std::string::npos;
                       if (!shaped) {
                           co_return http::make_problem(http::status::bad_request, "Invalid cursor",
                                                        "before must be an ISO timestamp");
                       }
                       before = *value;
                   }
                   json::array out;
                   for (const auto& message :
                        co_await list_messages(pool, actor, p.at("cid"), before)) {
                       json::object item{{"id", message.id},
                                         {"sender_id", message.sender_id},
                                         {"sender_username", message.sender_username},
                                         {"body", message.body},
                                         {"iv", message.iv},
                                         {"key_generation", message.key_generation},
                                         {"created_at", message.created_at}};
                       if (message.has_attachment()) {
                           item["attachment"] = attachment_json(message);
                       }
                       out.push_back(std::move(item));
                   }
                   co_return http::make_json(http::status::ok, out);
               });

    routes.add(http::verb::post, "/api/v1/messages/{cid}",
               [&pool, fed, attachment_json](const request& req,
                                             const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   // Omitted key_generation (the tray) lands on the current era.
                   std::optional<int> key_generation;
                   if (const auto* value = body.if_contains("key_generation");
                       value != nullptr && value->is_number()) {
                       key_generation = static_cast<int>(value->as_int64());
                   }
                   // Omitted attachment_id: a plain text message.
                   std::string attachment_id;
                   if (const auto* value = body.if_contains("attachment_id");
                       value != nullptr && value->is_string()) {
                       attachment_id = std::string{value->get_string()};
                   }
                   const auto message = co_await send_message(
                       pool, actor, p.at("cid"), http::require_string(body, "body"),
                       http::require_string(body, "iv"), key_generation,
                       fed != nullptr ? fed->domain() : std::string{}, attachment_id);
                   json::object out{{"id", message.id},
                                    {"sender_id", message.sender_id},
                                    {"sender_username", message.sender_username},
                                    {"body", message.body},
                                    {"iv", message.iv},
                                    {"key_generation", message.key_generation},
                                    {"created_at", message.created_at}};
                   if (message.has_attachment()) {
                       out["attachment"] = attachment_json(message);
                   }
                   co_return http::make_json(http::status::created, std::move(out));
               });

    // Chat attachments: the client uploads opaque ciphertext before the send
    // that claims it; the body may name the sealing era (the send re-checks it).
    routes.add(http::verb::post, "/api/v1/chat/{cid}/attachments",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   std::optional<int> key_generation;
                   if (const auto* value = body.if_contains("key_generation");
                       value != nullptr && value->is_number()) {
                       key_generation = static_cast<int>(value->as_int64());
                   }
                   const auto id = co_await send_chat_attachment(
                       pool, actor, p.at("cid"), http::require_string(body, "name"),
                       http::require_string(body, "mime"), http::require_string(body, "iv"),
                       http::require_string(body, "data"), key_generation);
                   co_return http::make_json(http::status::created, json::object{{"id", id}});
               });

    routes.add(http::verb::get, "/api/v1/chat/attachments/{aid}",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto data = co_await get_chat_attachment(pool, actor, p.at("aid"));
                   co_return http::make_json(http::status::ok,
                                             json::object{{"conversation_id", data.conversation_id},
                                                          {"name", data.name},
                                                          {"mime", data.mime},
                                                          {"iv", data.iv},
                                                          {"data", data.data}});
               });

    routes.add(http::verb::post, "/api/v1/messages/{cid}/read",
               [&pool, fed](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   co_await mark_conversation_read(pool, actor, p.at("cid"),
                                                   fed != nullptr ? fed->domain() : std::string{});
                   co_return http::make_json(http::status::ok, json::object{{"ok", true}});
               });

    // WebRTC call signaling: the body is a sealed envelope this server only
    // relays — membership gates who can ring whom, the payload stays opaque.
    routes.add(
        http::verb::post, "/api/v1/conversations/{cid}/call-signal",
        [&pool, fed, hub](const request& req, const params& p) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            const auto body = http::require_object(req);
            std::vector<std::string> to;
            if (const auto* value = body.if_contains("to"); value != nullptr && value->is_array()) {
                for (const auto& item : value->as_array()) {
                    if (!item.is_string()) {
                        throw http::http_error{http::status::bad_request, "Invalid targets",
                                               "to must be an array of user ids"};
                    }
                    to.push_back(std::string{item.as_string()});
                }
            }
            const auto report = co_await relay_call_signal(
                pool, actor, p.at("cid"), http::require_string(body, "blob"),
                http::require_string(body, "iv"), to,
                fed != nullptr ? fed->domain() : std::string{}, hub);
            if (report.federated && fed != nullptr) {
                fed->kick(); // ship the outbox rows now, not on the next poll
            }
            // The delivery report lets the caller react right away —
            // "offline" instead of a ring that times out unanswered.
            json::array delivered;
            json::array offline;
            for (const auto& id : report.delivered) {
                delivered.push_back(json::string{id});
            }
            for (const auto& id : report.offline) {
                offline.push_back(json::string{id});
            }
            co_return http::make_json(
                http::status::ok,
                json::object{{"delivered", std::move(delivered)}, {"offline", std::move(offline)}});
        });

    routes.add(http::verb::delete_, "/api/v1/messages/{cid}",
               [&pool, fed](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   co_await leave_conversation(pool, actor, p.at("cid"),
                                               fed != nullptr ? fed->domain() : std::string{});
                   response res{http::status::no_content, 11};
                   res.prepare_payload();
                   co_return res;
               });

    routes.add(http::verb::post, "/api/v1/messages/{cid}/members",
               [&pool, fed](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   co_await add_conversation_member(pool, actor, p.at("cid"),
                                                    http::require_string(body, "user_id"),
                                                    fed != nullptr ? fed->domain() : std::string{});
                   co_return http::make_json(http::status::ok, json::object{{"ok", true}});
               });

    // Everyone the caller may address: all local users (keyed or not) plus their own accepted
    // remote friends; remote users appear one at a time, only to whoever befriended them.
    routes.add(http::verb::get, "/api/v1/chat/people",
               [&pool](const request& req, const params&) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   auto rows = co_await pool.query(
                       "SELECT u.id::text, u.username, u.domain, "
                       "EXISTS(SELECT 1 FROM chat_identities i WHERE i.user_id = u.id)"
                       "::int::text AS keyed "
                       "FROM users u "
                       "WHERE u.domain = '' AND u.id <> $1::uuid AND NOT u.disabled "
                       "AND u.deleted_at IS NULL "
                       "UNION "
                       "SELECT u.id::text, u.username, u.domain, "
                       "EXISTS(SELECT 1 FROM chat_identities i WHERE i.user_id = u.id)"
                       "::int::text FROM friendships f "
                       "JOIN users u ON u.id = CASE WHEN f.requester = $1::uuid THEN f.addressee "
                       "ELSE f.requester END "
                       "WHERE (f.requester = $1::uuid OR f.addressee = $1::uuid) "
                       "AND f.state = 'accepted' AND u.domain <> '' "
                       "AND NOT u.disabled AND u.deleted_at IS NULL "
                       "ORDER BY username, domain",
                       std::vector<std::optional<std::string>>{actor.id});
                   json::array people;
                   for (const auto& row : rows.rows) {
                       const std::string username{*row.cells[1]};
                       const std::string domain{row.cells[2].value_or("")};
                       people.push_back(json::object{
                           {"id", *row.cells[0]},
                           {"username", username},
                           {"domain", domain},
                           {"handle", domain.empty() ? username : username + "@" + domain},
                           {"has_chat_key", *row.cells[3] == "1"}});
                   }
                   // Bare array, like every other list route — the client's
                   // asArr() reads the body directly.
                   co_return http::make_json(http::status::ok, std::move(people));
               });

    // Domains the caller can address: names only (with the trust mode), so the Add-friend
    // field can hint at known servers. No user of any domain is listed here.
    routes.add(http::verb::get, "/api/v1/chat/domains",
               [&pool, fed](const request& req, const params&) -> http::net::awaitable<response> {
                   (void)co_await auth::require_user(pool, req);
                   json::array domains;
                   domains.push_back(json::object{{"domain", ""}, {"label", "Local"}});
                   if (fed != nullptr) {
                       for (const auto& friend_ : fed->friends()) {
                           domains.push_back(json::object{{"domain", friend_.domain},
                                                          {"label", friend_.domain},
                                                          {"mode", friend_.mode}});
                       }
                   }
                   // Bare array, like every other list route.
                   co_return http::make_json(http::status::ok, std::move(domains));
               });

    // ---- chat end-to-end encryption (blobs only, like the vault) -----------------

    routes.add(http::verb::get, "/api/v1/chat/identity",
               [&pool](const request& req, const params&) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto identity = co_await get_chat_identity(pool, actor);
                   if (!identity.has_value()) {
                       co_return http::make_problem(http::status::not_found, "No chat identity");
                   }
                   co_return http::make_json(http::status::ok,
                                             json::object{{"public_key", identity->public_key},
                                                          {"blob", identity->blob},
                                                          {"iv", identity->iv}});
               });

    routes.add(http::verb::put, "/api/v1/chat/identity",
               [&pool](const request& req, const params&) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   const auto public_key = http::require_string(body, "public_key");
                   if (!is_p256_spki(public_key)) {
                       co_return http::make_problem(http::status::bad_request, "Invalid key");
                   }
                   std::string blob, iv;
                   if (const auto* value = body.if_contains("blob");
                       value != nullptr && value->is_string()) {
                       blob = std::string{value->get_string()};
                   }
                   if (const auto* value = body.if_contains("iv");
                       value != nullptr && value->is_string()) {
                       iv = std::string{value->get_string()};
                   }
                   // Chat keys are always vault-sealed; device-only keys are
                   // not a thing (no vault — no chat).
                   if (blob.empty() || iv.empty()) {
                       co_return http::make_problem(http::status::bad_request,
                                                    "Chat key must be vault-sealed",
                                                    "blob and iv carry the sealed private key");
                   }
                   co_await put_chat_identity(pool, actor, public_key, blob, iv);
                   co_return http::make_json(http::status::ok, json::object{{"ok", true}});
               });

    routes.add(http::verb::get, "/api/v1/conversations/{cid}/member-keys",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   json::array out;
                   for (const auto& key :
                        co_await list_conversation_member_keys(pool, actor, p.at("cid"))) {
                       out.push_back(json::object{{"user_id", key.user_id},
                                                  {"username", key.username},
                                                  {"public_key", key.public_key}});
                   }
                   co_return http::make_json(http::status::ok, out);
               });

    routes.add(http::verb::get, "/api/v1/conversations/{cid}/keys",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   json::array out;
                   for (const auto& bag :
                        co_await list_conversation_keys(pool, actor, p.at("cid"))) {
                       out.push_back(json::object{{"user_id", bag.user_id},
                                                  {"wrapped_by", bag.wrapped_by},
                                                  {"wrapped_by_key", bag.wrapped_by_key},
                                                  {"blob", bag.blob},
                                                  {"iv", bag.iv},
                                                  {"generation", bag.generation}});
                   }
                   co_return http::make_json(http::status::ok, out);
               });

    // Writes the bags as a new era (numbered above the current highest). replace (default) is
    // the hard cut on a chat-key change; extend appends — membership additions.
    routes.add(http::verb::put, "/api/v1/conversations/{cid}/keys",
               [&pool, fed](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   const auto* bags = body.if_contains("bags");
                   if (bags == nullptr || !bags->is_array() || bags->as_array().size() > 64) {
                       co_return http::make_problem(http::status::bad_request, "Invalid request",
                                                    "bags must be an array (max 64)");
                   }
                   std::string mode = "replace";
                   if (const auto* value = body.if_contains("mode");
                       value != nullptr && value->is_string()) {
                       mode = std::string{value->get_string()};
                   }
                   std::vector<std::pair<std::string, key_bag>> parsed;
                   for (const auto& value : bags->as_array()) {
                       if (!value.is_object()) {
                           co_return http::make_problem(http::status::bad_request, "Invalid bag");
                       }
                       const auto& obj = value.as_object();
                       const auto* user_id = obj.if_contains("user_id");
                       const auto* blob = obj.if_contains("blob");
                       const auto* iv = obj.if_contains("iv");
                       if (user_id == nullptr || !user_id->is_string() || blob == nullptr ||
                           !blob->is_string() || iv == nullptr || !iv->is_string()) {
                           co_return http::make_problem(http::status::bad_request, "Invalid bag");
                       }
                       parsed.emplace_back(std::string{user_id->as_string()},
                                           key_bag{.user_id = std::string{user_id->as_string()},
                                                   .wrapped_by = actor.id,
                                                   .wrapped_by_key = "",
                                                   .blob = std::string{blob->as_string()},
                                                   .iv = std::string{iv->as_string()}});
                   }
                   const int era = co_await put_conversation_keys(
                       pool, actor, p.at("cid"), parsed, mode,
                       fed != nullptr ? fed->domain() : std::string{});
                   co_return http::make_json(http::status::ok,
                                             json::object{{"ok", true}, {"generation", era}});
               });

    // ---- notifications ----------------------------------------------------------

    routes.add(http::verb::get, "/api/v1/notifications",
               [&pool](const request& req, const params&) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   json::array out;
                   for (const auto& note : co_await list_notifications(pool, actor)) {
                       out.push_back(json::object{{"id", note.id},
                                                  {"kind", note.kind},
                                                  {"title", note.title},
                                                  {"body", note.body},
                                                  {"link", note.link},
                                                  {"unread", note.unread},
                                                  {"created_at", note.created_at}});
                   }
                   co_return http::make_json(http::status::ok, out);
               });

    routes.add(http::verb::get, "/api/v1/notifications/unread-count",
               [&pool](const request& req, const params&) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   co_return http::make_json(
                       http::status::ok,
                       json::object{{"count", co_await unread_notification_count(pool, actor)}});
               });

    routes.add(http::verb::post, "/api/v1/notifications/read",
               [&pool](const request& req, const params&) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   co_await mark_notifications_read(pool, actor);
                   co_return http::make_json(http::status::ok, json::object{{"ok", true}});
               });

    routes.add(http::verb::delete_, "/api/v1/notifications/{id}",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   co_await delete_notification(pool, actor, p.at("id"));
                   response res{http::status::no_content, 11};
                   res.prepare_payload();
                   co_return res;
               });

    routes.add(http::verb::delete_, "/api/v1/notifications",
               [&pool](const request& req, const params&) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   co_await clear_notifications(pool, actor);
                   response res{http::status::no_content, 11};
                   res.prepare_payload();
                   co_return res;
               });

    // ---- notification preferences: spaces off by default, chat on --------------
    routes.add(http::verb::get, "/api/v1/notifications/prefs",
               [&pool](const request& req, const params&) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   auto chat = co_await pool.query(
                       "SELECT chat_notify::int::text FROM users WHERE id = $1::uuid", {actor.id});
                   auto spaces = co_await pool.query(
                       "SELECT space_id::text FROM space_notify WHERE user_id = $1::uuid",
                       {actor.id});
                   json::array ids;
                   for (const auto& row : spaces.rows) {
                       ids.push_back(json::string(*row.cells[0]));
                   }
                   co_return http::make_json(
                       http::status::ok,
                       json::object{{"chat", !chat.rows.empty() && *chat.rows[0].cells[0] == "1"},
                                    {"spaces", std::move(ids)}});
               });

    routes.add(
        http::verb::put, "/api/v1/notifications/prefs",
        [&pool](const request& req, const params&) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            const auto body = http::require_object(req);
            if (const auto* chat = body.if_contains("chat"); chat != nullptr && chat->is_bool()) {
                co_await pool.query("UPDATE users SET chat_notify = $2 WHERE id = $1::uuid",
                                    {actor.id, chat->as_bool() ? "true" : "false"});
            }
            if (const auto* sid = body.if_contains("space_id");
                sid != nullptr && sid->is_string()) {
                const auto role = co_await role_on_space(pool, actor, sid->get_string());
                if (role < access_role::viewer) {
                    throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
                }
                bool enabled = false;
                if (const auto* value = body.if_contains("enabled");
                    value != nullptr && value->is_bool()) {
                    enabled = value->as_bool();
                }
                if (enabled) {
                    co_await pool.query(
                        "INSERT INTO space_notify (user_id, space_id) VALUES ($1::uuid, $2::uuid) "
                        "ON CONFLICT DO NOTHING",
                        {actor.id, std::string{sid->get_string()}});
                } else {
                    co_await pool.query("DELETE FROM space_notify WHERE user_id = $1::uuid "
                                        "AND space_id = $2::uuid",
                                        {actor.id, std::string{sid->get_string()}});
                }
            }
            co_return http::make_json(http::status::ok, json::object{{"ok", true}});
        });

    // ---- presence: explicit app-activity reports --------------------------------
    routes.add(http::verb::post, "/api/v1/presence",
               [&pool](const request& req, const params&) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   const auto status = http::require_string(body, "status");
                   if (status != "online" && status != "away") {
                       throw http::http_error{http::status::bad_request, "Invalid status",
                                              "status must be 'online' or 'away'"};
                   }
                   co_await pool.query("UPDATE users SET presence_status = $2, presence_at = now() "
                                       "WHERE id = $1::uuid",
                                       {actor.id, status});
                   co_return http::make_json(http::status::ok, json::object{{"ok", true}});
               });

} // wire_chat_routes

} // namespace ether::sync
