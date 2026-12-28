// Social routes: friend requests/friendships and the block list (moved here
// from the vault routes). All user-scoped — no admin gate anywhere.
#include "routes_detail.hpp"

#include <boost/json.hpp>
#include <string>

#include <ether/auth/http.hpp>
#include <ether/http/json.hpp>
#include <ether/http/problem.hpp>

namespace ether::sync {

void wire_social_routes(http::router& routes, db::pool& pool, fed::instance* fed) {
    routes.add(http::verb::get, "/api/v1/friends",
               [&pool](const request& req, const params&) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   json::array out;
                   for (const auto& f : co_await list_friends(pool, actor)) {
                       out.push_back(json::object{{"id", f.user_id},
                                                  {"username", f.username},
                                                  {"domain", f.domain},
                                                  {"handle", f.handle},
                                                  {"presence", f.presence}});
                   }
                   co_return http::make_json(http::status::ok, out);
               });

    routes.add(http::verb::get, "/api/v1/friends/requests",
               [&pool](const request& req, const params&) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   json::array out;
                   for (const auto& r : co_await list_friend_requests(pool, actor)) {
                       out.push_back(json::object{{"id", r.id},
                                                  {"user_id", r.user_id},
                                                  {"username", r.username},
                                                  {"domain", r.domain},
                                                  {"handle", r.handle},
                                                  {"state", r.state},
                                                  {"direction", r.direction},
                                                  {"created_at", r.created_at}});
                   }
                   co_return http::make_json(http::status::ok, out);
               });

    routes.add(
        http::verb::post, "/api/v1/friends/requests",
        [&pool, fed](const request& req, const params&) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            const std::string handle = http::require_string(http::require_object(req), "handle");
            const std::string my_domain = fed != nullptr ? fed->domain() : std::string{};
            const auto at = handle.find('@');
            const std::string username = at == std::string::npos ? handle : handle.substr(0, at);
            const std::string domain =
                at == std::string::npos ? std::string{} : handle.substr(at + 1);
            if (at == std::string::npos || domain.empty() || domain == my_domain) {
                // Local users are available directly: chat with them,
                // share with them — no request step exists for them.
                throw http::http_error{
                    http::status::bad_request, "Local user",
                    "users on this server are available directly — friend requests are "
                    "for people on other servers (user@domain)"};
            }
            if (username.empty() || username.size() > 64 || domain.size() > 253 ||
                username.find('@') != std::string::npos) {
                throw http::http_error{http::status::bad_request, "Invalid handle",
                                       "expected user@domain"};
            }
            if (fed == nullptr || my_domain.empty()) {
                throw http::http_error{http::status::service_unavailable, "Federation is off",
                                       "set server.domain in ether.toml to friend people "
                                       "on other servers"};
            }
            if (!fed->friend_by_domain(domain).has_value()) {
                // First contact with an unpinned server: the TOFU
                // introduce carries our identity; the peer pins us,
                // stores the pending row on their side, and answers
                // with the one person we asked about — plus their
                // instance key so we pin them back.
                const auto ex = co_await net::this_coro::executor;
                // The requester's chat key rides the introduce so the peer
                // can wrap for their shadow from the first conversation.
                const auto key_rows = co_await pool.query(
                    "SELECT public_key FROM chat_identities WHERE user_id = $1::uuid", {actor.id});
                const std::string chat_key{
                    key_rows.rows.empty() ? std::string{} : key_rows.rows[0].cells[0].value_or("")};
                const auto answer = co_await fed::introduce_call(
                    ex, *fed, domain, actor.username + "@" + my_domain, username, chat_key);
                if (!answer.found) {
                    throw http::http_error{http::status::not_found, "Unknown user",
                                           "nobody called " + username + " is reachable on " +
                                               domain};
                }
                const std::string pair_role = my_domain < domain ? "client" : "server";
                co_await pool.query("INSERT INTO federation_peers (domain, public_key, pair, mode) "
                                    "VALUES ($1, $2, $3, 'social') "
                                    "ON CONFLICT (domain) DO UPDATE SET public_key = $2, "
                                    "updated_at = now()",
                                    {domain, answer.public_key, pair_role});
                fed->pin_peer(
                    fed::friend_pin{.domain = domain,
                                    .pair = pair_role,
                                    .mode = "social",
                                    .public_key_b64 = answer.public_key,
                                    .fingerprint = fed::peer_fingerprint(answer.public_key)});
                // The shadow for the befriendee, with the chat key the
                // introduce carried — they behave like a local user
                // from here on, but only for this requester.
                auto shadow = co_await pool.query(
                    "INSERT INTO users (username, domain, pass_hash) VALUES ($1, $2, "
                    "'!fed-shadow') ON CONFLICT (username, domain) DO UPDATE SET "
                    "username = $1 RETURNING id::text",
                    {username, domain});
                const std::string target_id{*shadow.rows[0].cells[0]};
                co_await pool.query("INSERT INTO chat_identities (user_id, public_key) "
                                    "VALUES ($1::uuid, $2) ON CONFLICT (user_id) DO UPDATE SET "
                                    "public_key = $2",
                                    {target_id, answer.target_chat_key});
                // Their introduce handler already stored the pending
                // row + notification; no outbox event for this one.
                const friend_request_row created = co_await send_friend_request(
                    pool, actor, target_id, username, domain, my_domain, true);
                co_return http::make_json(http::status::created,
                                          json::object{{"id", created.id},
                                                       {"user_id", created.user_id},
                                                       {"username", created.username},
                                                       {"domain", created.domain},
                                                       {"handle", created.handle},
                                                       {"state", created.state}});
            }
            // Pinned peer: the ordinary flow — resolve against the
            // peer's single-user directory and ride the outbox.
            const json::object resolved = co_await resolve_handle_principal(pool, fed, handle);
            // Materialize the strings: string_views into json
            // temporaries (and a fed->domain() ternary temporary)
            // dangle across a co_await — coroutine arguments are
            // copied into the frame after the call expression's
            // temporaries are gone.
            const std::string target_id{resolved.at("id").as_string()};
            const std::string target_username{resolved.at("username").as_string()};
            const std::string target_domain{resolved.at("domain").as_string()};
            const friend_request_row created = co_await send_friend_request(
                pool, actor, target_id, target_username, target_domain, my_domain);
            co_return http::make_json(http::status::created,
                                      json::object{{"id", created.id},
                                                   {"user_id", created.user_id},
                                                   {"username", created.username},
                                                   {"domain", created.domain},
                                                   {"handle", created.handle},
                                                   {"state", created.state}});
        });

    routes.add(http::verb::post, "/api/v1/friends/requests/{id}/accept",
               [&pool, fed](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const std::string my_domain = fed != nullptr ? fed->domain() : std::string{};
                   co_await accept_friend_request(pool, actor, p.at("id"), my_domain);
                   co_return http::make_json(http::status::ok, json::object{{"ok", true}});
               });

    routes.add(http::verb::post, "/api/v1/friends/requests/{id}/deny",
               [&pool, fed](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const std::string my_domain = fed != nullptr ? fed->domain() : std::string{};
                   co_await deny_friend_request(pool, actor, p.at("id"), my_domain);
                   co_return http::make_json(http::status::ok, json::object{{"ok", true}});
               });

    routes.add(http::verb::delete_, "/api/v1/friends/{uid}",
               [&pool, fed](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const std::string my_domain = fed != nullptr ? fed->domain() : std::string{};
                   co_await unfriend(pool, actor, p.at("uid"), my_domain);
                   co_return http::make_json(http::status::ok, json::object{{"ok", true}});
               });

    // ---- blocks (moved from the vault routes; handles may name federated users)

    routes.add(http::verb::get, "/api/v1/blocks",
               [&pool](const request& req, const params&) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   json::array out;
                   for (const auto& block : co_await list_blocks(pool, actor)) {
                       out.push_back(json::object{{"user_id", block.user_id},
                                                  {"username", block.username},
                                                  {"domain", block.domain},
                                                  {"handle", block.handle},
                                                  {"created_at", block.created_at}});
                   }
                   co_return http::make_json(http::status::ok, out);
               });

    routes.add(http::verb::post, "/api/v1/blocks",
               [&pool, fed](const request& req, const params&) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   // "handle" accepts username or user@domain; the legacy
                   // "username" key keeps the original callers working.
                   std::string handle;
                   if (const auto* value = body.if_contains("handle");
                       value != nullptr && value->is_string()) {
                       handle = std::string{value->get_string()};
                   } else {
                       handle = http::require_string(body, "username");
                   }
                   const json::object resolved =
                       co_await resolve_handle_principal(pool, fed, handle);
                   const block_entry entry = co_await block_user_by_id(
                       pool, actor, json::value{resolved.at("id")}.as_string().c_str());
                   co_return http::make_json(http::status::created,
                                             json::object{{"user_id", entry.user_id},
                                                          {"username", entry.username},
                                                          {"domain", entry.domain},
                                                          {"handle", entry.handle},
                                                          {"created_at", entry.created_at}});
               });

    routes.add(http::verb::delete_, "/api/v1/blocks/{uid}",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   co_await unblock_user(pool, actor, p.at("uid"));
                   response res{http::status::no_content, 11};
                   res.prepare_payload();
                   co_return res;
               });
}

} // namespace ether::sync
