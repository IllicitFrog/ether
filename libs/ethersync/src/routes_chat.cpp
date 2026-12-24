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

namespace {

std::optional<std::vector<unsigned char>> base64_decode(std::string_view in) {
    const auto value_of = [](char c) -> int {
        if (c >= 'A' && c <= 'Z')
            return c - 'A';
        if (c >= 'a' && c <= 'z')
            return c - 'a' + 26;
        if (c >= '0' && c <= '9')
            return c - '0' + 52;
        if (c == '+')
            return 62;
        if (c == '/')
            return 63;
        return -1;
    };
    while (!in.empty() && in.back() == '=') {
        in.remove_suffix(1);
    }
    std::vector<unsigned char> out;
    int buffer = 0;
    int bits = 0;
    for (const char c : in) {
        const int v = value_of(c);
        if (v < 0) {
            return std::nullopt;
        }
        buffer = (buffer << 6) | v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<unsigned char>((buffer >> bits) & 0xff));
        }
    }
    return out;
}

// A bare ECDH P-256 SPKI is fixed except for the point: 26 DER header
// bytes, then 0x04 + 64 coordinate bytes. Junk would fail at peers anyway.
bool is_p256_spki(const std::string& text) {
    static constexpr std::array<unsigned char, 26> kPrefix = {
        0x30, 0x59, 0x30, 0x13, 0x06, 0x07, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x02, 0x01,
        0x06, 0x08, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x03, 0x01, 0x07, 0x03, 0x42, 0x00};
    const auto der = base64_decode(text);
    return der.has_value() && der->size() == 91 &&
           std::equal(kPrefix.begin(), kPrefix.end(), der->begin()) && (*der)[26] == 0x04;
}

} // namespace

void wire_chat_routes(http::router& routes, db::pool& pool, fed::instance* fed) {
    // Resolve a handle (local username or user@domain against a friend's
    // directory): creates the shadow principal locally (with the remote ECDH
    // public key) and returns its uuid so the normal conversation/keys flows
    // work unchanged.
    routes.add(http::verb::post, "/api/v1/chat/resolve",
               [&pool, fed](const request& req, const params&) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   (void)actor;
                   const std::string handle =
                       http::require_string(http::require_object(req), "handle");
                   json::object resolved = co_await resolve_handle_principal(pool, fed, handle);
                   const std::string username{resolved.at("username").as_string()};
                   const std::string domain{resolved.at("domain").as_string()};
                   resolved["handle"] = domain.empty() ? username : username + "@" + domain;
                   co_return http::make_json(http::status::ok, resolved);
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
                            {"last_at", c.last_at},
                            {"unread", c.unread},
                            {"keys_stale", c.keys_stale},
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

    routes.add(
        http::verb::post, "/api/v1/messages",
        [&pool, convo_json](const request& req, const params&) -> http::net::awaitable<response> {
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
                co_await create_conversation(pool, actor, member_ids, title, &existing);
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
                                                  {"key_generation", message.key_generation},
                                                  {"created_at", message.created_at}});
                   }
                   co_return http::make_json(http::status::ok, out);
               });

    routes.add(
        http::verb::post, "/api/v1/messages/{cid}",
        [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            const auto body = http::require_object(req);
            // Omitted key_generation (the tray) lands on the current era.
            std::optional<int> key_generation;
            if (const auto* value = body.if_contains("key_generation");
                value != nullptr && value->is_number()) {
                key_generation = static_cast<int>(value->as_int64());
            }
            const auto message =
                co_await send_message(pool, actor, p.at("cid"), http::require_string(body, "body"),
                                      http::require_string(body, "iv"), key_generation);
            co_return http::make_json(http::status::created,
                                      json::object{{"id", message.id},
                                                   {"sender_id", message.sender_id},
                                                   {"sender_username", message.sender_username},
                                                   {"body", message.body},
                                                   {"iv", message.iv},
                                                   {"key_generation", message.key_generation},
                                                   {"created_at", message.created_at}});
        });

    routes.add(http::verb::post, "/api/v1/messages/{cid}/read",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   co_await mark_conversation_read(pool, actor, p.at("cid"));
                   co_return http::make_json(http::status::ok, json::object{{"ok", true}});
               });

    routes.add(http::verb::delete_, "/api/v1/messages/{cid}",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   co_await leave_conversation(pool, actor, p.at("cid"));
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
    // picker offers that server's actual users. Federation off still serves
    // the local listing — only friend domains need it.
    routes.add(
        http::verb::get, "/api/v1/chat/people",
        [&pool, fed](const request& req, const params&) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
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
            if (fed == nullptr || fed->domain().empty()) {
                throw http::http_error{http::status::service_unavailable, "Federation is off",
                                       "set server.domain in ether.toml"};
            }
            const auto friend_ = fed->friend_by_domain(domain);
            if (!friend_.has_value()) {
                throw http::http_error{http::status::forbidden, "Not a friend",
                                       "no pinned federation peer for " + domain};
            }
            // An offline friend must not break the picker: it just
            // contributes nobody this time.
            json::array people;
            try {
                auto executor = co_await net::this_coro::executor;
                const auto listing =
                    co_await fed::call(executor, *fed, *friend_, "GET", "/federation/v1/directory");
                for (const auto& name : listing.as_object().at("users").as_array()) {
                    people.push_back(json::string(std::string{name.as_string()} + "@" + domain));
                }
            } catch (const std::exception& err) {
                spdlog::warn("directory dial to {} failed: {}", domain, err.what());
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

    // Writes the bags as a new era (the server numbers it above the current
    // highest). replace (default) is the hard cut on a chat-key change;
    // extend appends without touching prior eras — membership additions.
    routes.add(http::verb::put, "/api/v1/conversations/{cid}/keys",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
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
                   const int era =
                       co_await put_conversation_keys(pool, actor, p.at("cid"), parsed, mode);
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
