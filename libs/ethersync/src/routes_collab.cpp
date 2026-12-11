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
#include <ether/sync/repo.hpp>
#include <ether/sync/scraper.hpp>

namespace ether::sync {

void wire_collab_routes(http::router& routes, db::pool& pool) {
    // ---- collaboration ---------------------------------------------------------
    routes.add(http::verb::post, "/api/v1/grants",
               [&pool](const request& req, const params&) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   std::optional<std::string> node_id;
                   if (const auto* value = body.if_contains("node_id");
                       value != nullptr && value->is_string()) {
                       node_id = std::string{value->get_string()};
                   }
                   const auto sid = http::require_string(body, "space_id");
                   const auto principal_type = http::require_string(body, "principal_type");
                   const auto principal = http::require_string(body, "principal");
                   const auto role = http::require_string(body, "role");
                   co_return http::make_json(
                       http::status::created,
                       grant_json(co_await create_grant(pool, actor, node_id, sid, principal_type,
                                                        principal, role)));
               });

    routes.add(http::verb::get, "/api/v1/nodes/{nid}/grants",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   json::array grants;
                   for (const auto& grant : co_await list_node_grants(pool, actor, p.at("nid"))) {
                       grants.push_back(grant_json(grant));
                   }
                   co_return http::make_json(http::status::ok, grants);
               });

    routes.add(http::verb::get, "/api/v1/spaces/{sid}/grants",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   json::array grants;
                   for (const auto& grant : co_await list_space_grants(pool, actor, p.at("sid"))) {
                       grants.push_back(grant_json(grant));
                   }
                   co_return http::make_json(http::status::ok, grants);
               });

    routes.add(http::verb::delete_, "/api/v1/grants/{id}",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   co_await revoke_grant(pool, actor, p.at("id"));
                   response res{http::status::no_content, 11};
                   res.prepare_payload();
                   co_return res;
               });

    routes.add(http::verb::get, "/api/v1/shared-with-me",
               [&pool](const request& req, const params&) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   json::array entries;
                   for (const auto& entry : co_await shared_with_me(pool, actor)) {
                       entries.push_back(shared_json(entry));
                   }
                   co_return http::make_json(http::status::ok, entries);
               });

    routes.add(http::verb::post, "/api/v1/groups",
               [&pool](const request& req, const params&) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   const auto group =
                       co_await create_group(pool, actor, http::require_string(body, "name"));
                   co_return http::make_json(http::status::created,
                                             json::object{{"id", group.id},
                                                          {"name", group.name},
                                                          {"owned", true},
                                                          {"members", 0},
                                                          {"created_at", group.created_at}});
               });

    routes.add(http::verb::get, "/api/v1/groups",
               [&pool](const request& req, const params&) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   json::array groups;
                   for (const auto& group : co_await list_groups(pool, actor)) {
                       groups.push_back(json::object{{"id", group.id},
                                                     {"name", group.name},
                                                     {"owned", group.owned},
                                                     {"members", group.members},
                                                     {"created_at", group.created_at}});
                   }
                   co_return http::make_json(http::status::ok, groups);
               });

    routes.add(http::verb::delete_, "/api/v1/groups/{gid}",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   co_await delete_group(pool, actor, p.at("gid"));
                   response res{http::status::no_content, 11};
                   res.prepare_payload();
                   co_return res;
               });

    routes.add(http::verb::get, "/api/v1/groups/{gid}/members",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   json::array members;
                   for (const auto& member :
                        co_await list_group_members(pool, actor, p.at("gid"))) {
                       members.push_back(json::object{{"user_id", member.user_id},
                                                      {"username", member.username},
                                                      {"added_at", member.added_at}});
                   }
                   co_return http::make_json(http::status::ok, members);
               });

    routes.add(http::verb::post, "/api/v1/groups/{gid}/members",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   const auto member = co_await add_group_member(
                       pool, actor, p.at("gid"), http::require_string(body, "username"));
                   co_return http::make_json(
                       http::status::created,
                       json::object{{"user_id", member.user_id}, {"username", member.username}});
               });

    routes.add(http::verb::delete_, "/api/v1/groups/{gid}/members/{uid}",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   co_await remove_group_member(pool, actor, p.at("gid"), p.at("uid"));
                   response res{http::status::no_content, 11};
                   res.prepare_payload();
                   co_return res;
               });

    // Cheap existence probe so sync clients skip uploading known chunks.
    routes.add(http::verb::head, "/api/v1/chunks/{hash}",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   co_await auth::require_user(pool, req);
                   auto known = co_await pool.query(
                       "SELECT 1 FROM chunks WHERE hash = decode($1, 'hex')", {p.at("hash")});
                   response res{known.rows.empty() ? http::status::not_found : http::status::ok,
                                11};
                   res.prepare_payload();
                   co_return res;
               });

} // wire_collab_routes

} // namespace ether::sync
