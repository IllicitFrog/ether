#include "routes_detail.hpp"

#include <boost/json.hpp>
#include <boost/url.hpp>
#include <chrono>
#include <optional>
#include <string>

#include <spdlog/spdlog.h>

#include <ether/auth/http.hpp>
#include <ether/auth/password.hpp>
#include <ether/content/hash.hpp>
#include <ether/http/json.hpp>
#include <ether/http/problem.hpp>
#include <ether/image/image.hpp>
#include <ether/sync/federation.hpp>
#include <ether/sync/repo.hpp>
#include <ether/sync/scraper.hpp>

namespace ether::sync {

void wire_chat_routes(http::router& routes, db::pool& pool, fed::instance* fed) {
    // Resolve a user@domain handle against a friend's directory: creates the
    // shadow principal locally (with the remote ECDH public key) and returns
    // its uuid so the normal conversation/keys flows work unchanged.
    routes.add(
        http::verb::post, "/api/v1/chat/resolve",
        [&pool, fed](const request& req, const params&) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            if (fed == nullptr || fed->domain().empty()) {
                throw http::http_error{http::status::service_unavailable, "Federation is off",
                                       "set server.domain and [[friends]]"};
            }
            const std::string handle = http::require_string(http::require_object(req), "handle");
            const auto at = handle.find('@');
            if (at == std::string::npos || at == 0 || at + 1 == handle.size()) {
                throw http::http_error{http::status::bad_request, "Invalid handle",
                                       "expected user@domain"};
            }
            const std::string username = handle.substr(0, at);
            const std::string domain = handle.substr(at + 1);
            const auto* friend_ = fed->friend_by_domain(domain);
            if (friend_ == nullptr) {
                throw http::http_error{http::status::forbidden, "Not a friend",
                                       "no [[friends]] entry for " + domain};
            }
            auto executor = co_await net::this_coro::executor;
            const auto entry = co_await fed::call(executor, *fed, *friend_, "GET",
                                                  "/federation/v1/directory/" + username);
            const std::string public_key{entry.as_object().at("public_key").as_string()};
            // A key the browser cannot base64-decode turns into a cryptic
            // client-side InvalidCharacterError minutes later — reject it here.
            if (public_key.empty() || public_key.size() > 512 ||
                public_key.find_first_not_of(
                    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/=") !=
                    std::string::npos) {
                throw http::http_error{http::status::bad_gateway, "Bad remote key",
                                       "the friend returned an unusable public key for " + handle};
            }
            // Upsert the shadow principal + its chat identity.
            auto shadow = co_await pool.query(
                "INSERT INTO users (username, domain, pass_hash) VALUES ($1, $2, "
                "'!fed-shadow') ON CONFLICT (username, domain) DO UPDATE SET username = $1 "
                "RETURNING id::text, username, domain",
                std::vector<std::optional<std::string>>{username, domain});
            const std::string user_id{*shadow.rows[0].cells[0]};
            co_await pool.query(
                "INSERT INTO chat_identities (user_id, public_key) VALUES ($1::uuid, $2) "
                "ON CONFLICT (user_id) DO UPDATE SET public_key = $2",
                std::vector<std::optional<std::string>>{user_id, public_key});
            co_return http::make_json(http::status::ok,
                                      json::object{{"id", user_id},
                                                   {"username", *shadow.rows[0].cells[1]},
                                                   {"domain", *shadow.rows[0].cells[2]},
                                                   {"handle", username + "@" + domain}});
        });
    // ---- private messages -------------------------------------------------------

    const auto convo_json = [](const conversation_summary& c) {
        json::array members;
        for (const auto& member : c.members) {
            members.push_back(json::object{{"id", member.user_id},
                                           {"username", member.username},
                                           {"read_at", member.read_at},
                                           {"presence", member.presence}});
        }
        return json::object{{"id", c.id},
                            {"kind", c.kind},
                            {"title", c.title},
                            {"last_body", c.last_body},
                            {"last_at", c.last_at},
                            {"unread", c.unread},
                            {"members", std::move(members)}};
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
               [&pool, convo_json, fed](const request& req,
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
                                                    fed != nullptr ? fed->domain() : "");
                   co_return http::make_json(existing ? http::status::ok : http::status::created,
                                             convo_json(convo));
               });

    routes.add(http::verb::get, "/api/v1/messages/{cid}",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   json::array out;
                   for (const auto& message : co_await list_messages(pool, actor, p.at("cid"))) {
                       out.push_back(json::object{{"id", message.id},
                                                  {"sender_id", message.sender_id},
                                                  {"sender_username", message.sender_username},
                                                  {"body", message.body},
                                                  {"iv", message.iv},
                                                  {"created_at", message.created_at}});
                   }
                   co_return http::make_json(http::status::ok, out);
               });

    routes.add(http::verb::post, "/api/v1/messages/{cid}",
               [&pool, fed](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   const auto message = co_await send_message(
                       pool, actor, p.at("cid"), http::require_string(body, "body"),
                       http::require_string(body, "iv"), fed != nullptr ? fed->domain() : "");
                   co_return http::make_json(
                       http::status::created,
                       json::object{{"id", message.id},
                                    {"sender_id", message.sender_id},
                                    {"sender_username", message.sender_username},
                                    {"body", message.body},
                                    {"iv", message.iv},
                                    {"created_at", message.created_at}});
               });

    routes.add(http::verb::post, "/api/v1/messages/{cid}/read",
               [&pool, fed](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   co_await mark_conversation_read(pool, actor, p.at("cid"),
                                                   fed != nullptr ? fed->domain() : "");
                   co_return http::make_json(http::status::ok, json::object{{"ok", true}});
               });

    routes.add(http::verb::delete_, "/api/v1/messages/{cid}",
               [&pool, fed](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   co_await leave_conversation(pool, actor, p.at("cid"),
                                               fed != nullptr ? fed->domain() : "");
                   response res{http::status::no_content, 11};
                   res.prepare_payload();
                   co_return res;
               });

    routes.add(http::verb::post, "/api/v1/messages/{cid}/members",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   co_await add_conversation_member(pool, actor, p.at("cid"),
                                                    http::require_string(body, "user_id"));
                   co_return http::make_json(http::status::ok, json::object{{"ok", true}});
               });

    // People on a domain: our own keyed users for local, or the friend
    // server's live directory listing (as name@domain handles) so the
    // picker offers that server's actual users.
    routes.add(
        http::verb::get, "/api/v1/chat/people",
        [&pool, fed](const request& req, const params&) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            if (fed == nullptr || fed->domain().empty()) {
                throw http::http_error{http::status::service_unavailable, "Federation is off",
                                       "set server.domain and [[friends]]"};
            }
            const std::string domain = query_param(req, "domain").value_or("");
            if (domain.empty()) {
                // Local domain: our own users.
                auto rows = co_await pool.query(
                    "SELECT u.username FROM users u WHERE u.domain = '' AND u.id <> $1::uuid "
                    "AND NOT u.disabled AND u.deleted_at IS NULL AND EXISTS "
                    "(SELECT 1 FROM chat_identities i WHERE i.user_id = u.id) "
                    "ORDER BY u.username",
                    std::vector<std::optional<std::string>>{actor.id});
                json::array people;
                for (const auto& row : rows.rows) {
                    people.push_back(json::string(*row.cells[0]));
                }
                co_return http::make_json(http::status::ok,
                                          json::object{{"people", std::move(people)}});
            }
            const auto* friend_ = fed->friend_by_domain(domain);
            if (friend_ == nullptr) {
                throw http::http_error{http::status::forbidden, "Not a friend",
                                       "no [[friends]] entry for " + domain};
            }
            auto executor = co_await net::this_coro::executor;
            const auto listing =
                co_await fed::call(executor, *fed, *friend_, "GET", "/federation/v1/directory");
            json::array people;
            for (const auto& name : listing.as_object().at("users").as_array()) {
                people.push_back(json::string(std::string{name.as_string()} + "@" + domain));
            }
            co_return http::make_json(http::status::ok,
                                      json::object{{"people", std::move(people)}});
        });

    // Domains the caller can address: local plus direct friends. Feeds the
    // new-message picker's domain dropdown.
    routes.add(http::verb::get, "/api/v1/chat/domains",
               [&pool, fed](const request& req, const params&) -> http::net::awaitable<response> {
                   (void)co_await auth::require_user(pool, req);
                   json::array domains;
                   domains.push_back(json::object{{"domain", ""}, {"label", "Local"}});
                   if (fed != nullptr) {
                       for (const auto& friend_ : fed->friends()) {
                           domains.push_back(
                               json::object{{"domain", friend_.domain}, {"label", friend_.domain}});
                       }
                   }
                   co_return http::make_json(http::status::ok,
                                             json::object{{"domains", std::move(domains)}});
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
                   if (public_key.empty() || public_key.size() > 4096) {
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
                                                  {"blob", bag.blob},
                                                  {"iv", bag.iv}});
                   }
                   co_return http::make_json(http::status::ok, out);
               });

    // Replaces the whole bag set (create, rotation on membership change, import).
    // `expected` is the member set the rotator saw; a mismatch is a 409 so
    // concurrent rotators cannot clobber each other's differently keyed wraps.
    routes.add(http::verb::put, "/api/v1/conversations/{cid}/keys",
               [&pool, fed](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   const auto* bags = body.if_contains("bags");
                   if (bags == nullptr || !bags->is_array() || bags->as_array().size() > 64) {
                       co_return http::make_problem(http::status::bad_request, "Invalid request",
                                                    "bags must be an array (max 64)");
                   }
                   std::optional<std::vector<std::string>> expected;
                   if (const auto* value = body.if_contains("expected");
                       value != nullptr && value->is_array()) {
                       expected = std::vector<std::string>{};
                       for (const auto& id : value->as_array()) {
                           if (id.is_string()) {
                               expected->push_back(std::string{id.as_string()});
                           }
                       }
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
                                                   .blob = std::string{blob->as_string()},
                                                   .iv = std::string{iv->as_string()}});
                   }
                   co_await put_conversation_keys(pool, actor, p.at("cid"), parsed, expected,
                                                  fed != nullptr ? fed->domain() : "");
                   co_return http::make_json(http::status::ok, json::object{{"ok", true}});
               });

    // Legacy import: plaintext rows, only for a not-yet-encrypted conversation.
    routes.add(http::verb::get, "/api/v1/conversations/{cid}/legacy",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   json::array out;
                   for (const auto& message :
                        co_await list_conversation_legacy(pool, actor, p.at("cid"))) {
                       out.push_back(json::object{{"id", message.id},
                                                  {"sender_id", message.sender_id},
                                                  {"sender_username", message.sender_username},
                                                  {"body", message.body},
                                                  {"created_at", message.created_at}});
                   }
                   co_return http::make_json(http::status::ok, out);
               });

    routes.add(
        http::verb::post, "/api/v1/conversations/{cid}/reseed",
        [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            const auto body = http::require_object(req);
            const auto* messages = body.if_contains("messages");
            const auto* bags = body.if_contains("bags");
            if (messages == nullptr || !messages->is_array() || messages->as_array().size() > 500 ||
                bags == nullptr || !bags->is_array() || bags->as_array().empty()) {
                co_return http::make_problem(http::status::bad_request, "Invalid request",
                                             "messages (max 500) and bags are required");
            }
            std::vector<message_row> parsed_messages;
            for (const auto& value : messages->as_array()) {
                if (!value.is_object()) {
                    co_return http::make_problem(http::status::bad_request, "Invalid message");
                }
                const auto& obj = value.as_object();
                parsed_messages.push_back(
                    message_row{.id = std::string{obj.at("id").as_string()},
                                .sender_id = {},
                                .sender_username = {},
                                .body = std::string{obj.at("body").as_string()},
                                .iv = std::string{obj.at("iv").as_string()},
                                .created_at = {}});
            }
            std::vector<key_bag> parsed_bags;
            for (const auto& value : bags->as_array()) {
                if (!value.is_object()) {
                    co_return http::make_problem(http::status::bad_request, "Invalid bag");
                }
                const auto& obj = value.as_object();
                parsed_bags.push_back(key_bag{.user_id = std::string{obj.at("user_id").as_string()},
                                              .wrapped_by = actor.id,
                                              .blob = std::string{obj.at("blob").as_string()},
                                              .iv = std::string{obj.at("iv").as_string()}});
            }
            co_await reseed_conversation(pool, actor, p.at("cid"), parsed_messages, parsed_bags);
            co_return http::make_json(http::status::ok, json::object{{"ok", true}});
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

    // ---- blocks -----------------------------------------------------------------

} // wire_chat_routes

} // namespace ether::sync
