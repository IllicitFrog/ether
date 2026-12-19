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

    routes.add(http::verb::post, "/api/v1/friends/requests",
               [&pool, fed](const request& req, const params&) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const std::string handle =
                       http::require_string(http::require_object(req), "handle");
                   const json::object resolved =
                       co_await resolve_handle_principal(pool, fed, handle);
                   // Materialize the strings: string_views into json
                   // temporaries (and a fed->domain() ternary temporary)
                   // dangle across a co_await — coroutine arguments are
                   // copied into the frame after the call expression's
                   // temporaries are gone.
                   const std::string target_id{resolved.at("id").as_string()};
                   const std::string target_username{resolved.at("username").as_string()};
                   const std::string target_domain{resolved.at("domain").as_string()};
                   const std::string my_domain = fed != nullptr ? fed->domain() : std::string{};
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

    // ---- group invites (approval-required membership) --------------------------

    routes.add(http::verb::post, "/api/v1/groups/{gid}/invites",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   const auto invited = co_await send_group_invite(
                       pool, actor, p.at("gid"),
                       std::string{json::value{body.at("user_id")}.as_string()});
                   co_return http::make_json(http::status::created,
                                             json::object{{"id", invited.id},
                                                          {"group_id", invited.group_id},
                                                          {"group_name", invited.group_name},
                                                          {"invitee", invited.invitee},
                                                          {"state", invited.state}});
               });

    routes.add(http::verb::get, "/api/v1/groups/{gid}/invites",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   json::array out;
                   for (const auto& invite :
                        co_await list_group_invites_for_group(pool, actor, p.at("gid"))) {
                       out.push_back(json::object{{"id", invite.id},
                                                  {"invitee", invite.invitee},
                                                  {"state", invite.state},
                                                  {"created_at", invite.created_at}});
                   }
                   co_return http::make_json(http::status::ok, out);
               });

    routes.add(http::verb::get, "/api/v1/group-invites",
               [&pool](const request& req, const params&) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   json::array out;
                   for (const auto& invite : co_await list_group_invites(pool, actor)) {
                       out.push_back(json::object{{"id", invite.id},
                                                  {"group_id", invite.group_id},
                                                  {"group_name", invite.group_name},
                                                  {"invitee", invite.invitee},
                                                  {"inviter", invite.inviter},
                                                  {"state", invite.state},
                                                  {"direction", invite.direction},
                                                  {"created_at", invite.created_at}});
                   }
                   co_return http::make_json(http::status::ok, out);
               });

    routes.add(http::verb::post, "/api/v1/group-invites/{id}/accept",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   co_await accept_group_invite(pool, actor, p.at("id"));
                   co_return http::make_json(http::status::ok, json::object{{"ok", true}});
               });

    routes.add(http::verb::post, "/api/v1/group-invites/{id}/deny",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   co_await deny_group_invite(pool, actor, p.at("id"));
                   co_return http::make_json(http::status::ok, json::object{{"ok", true}});
               });

    routes.add(http::verb::delete_, "/api/v1/group-invites/{id}",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   co_await cancel_group_invite(pool, actor, p.at("id"));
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
