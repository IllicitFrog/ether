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

void wire_board_routes(http::router& routes, db::pool& pool) {
    // ---- native spaces: message board & photo metadata -------------------------

    routes.add(http::verb::get, "/api/v1/spaces/{sid}/posts",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   // Opening the board consumes its thread notifications.
                   co_await consume_notifications(pool, actor, "board", p.at("sid"));
                   json::array out;
                   for (const auto& post : co_await list_posts(pool, actor, p.at("sid"))) {
                       out.push_back(post_json(post));
                   }
                   co_return http::make_json(http::status::ok, out);
               });

    routes.add(http::verb::post, "/api/v1/spaces/{sid}/posts",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   std::string title;
                   if (const auto* value = body.if_contains("title");
                       value != nullptr && value->is_string()) {
                       title = std::string{value->get_string()};
                   }
                   std::optional<std::string> parent;
                   if (const auto* value = body.if_contains("parent_id");
                       value != nullptr && value->is_string()) {
                       parent = std::string{value->get_string()};
                   }
                   std::optional<std::string> cover;
                   if (const auto* value = body.if_contains("cover_node_id");
                       value != nullptr && value->is_string()) {
                       cover = std::string{value->get_string()};
                   }
                   std::optional<std::string> category;
                   if (const auto* value = body.if_contains("category_id");
                       value != nullptr && value->is_string()) {
                       category = std::string{value->get_string()};
                   }
                   co_return http::make_json(
                       http::status::created,
                       post_json(co_await create_post(pool, actor, p.at("sid"), title,
                                                      http::require_string(body, "body"), parent,
                                                      cover, category)));
               });

    routes.add(http::verb::patch, "/api/v1/spaces/{sid}/posts/{pid}",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   co_return http::make_json(
                       http::status::ok,
                       post_json(co_await update_post(pool, actor, p.at("sid"), p.at("pid"),
                                                      http::require_string(body, "body"))));
               });

    routes.add(http::verb::delete_, "/api/v1/spaces/{sid}/posts/{pid}",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   co_await delete_post(pool, actor, p.at("sid"), p.at("pid"));
                   response res{http::status::no_content, 11};
                   res.prepare_payload();
                   co_return res;
               });

    routes.add(http::verb::post, "/api/v1/spaces/{sid}/posts/{pid}/pin",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   const auto& pinned = body.at("pinned");
                   if (!pinned.is_bool()) {
                       co_return http::make_problem(http::status::bad_request, "Invalid request",
                                                    "pinned must be true or false");
                   }
                   co_return http::make_json(http::status::ok, post_json(co_await pin_post(
                                                                   pool, actor, p.at("sid"),
                                                                   p.at("pid"), pinned.as_bool())));
               });

    // Locking freezes replies (the thread's author or the board's owner may
    // lock); unlock mirrors it with locked=false.
    routes.add(http::verb::post, "/api/v1/spaces/{sid}/posts/{pid}/lock",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   const auto& locked = body.at("locked");
                   if (!locked.is_bool()) {
                       co_return http::make_problem(http::status::bad_request, "Invalid request",
                                                    "locked must be true or false");
                   }
                   co_return http::make_json(http::status::ok, post_json(co_await lock_post(
                                                                   pool, actor, p.at("sid"),
                                                                   p.at("pid"), locked.as_bool())));
               });

    // Move a thread between categories (owner or admin); null = General.
    routes.add(http::verb::post, "/api/v1/spaces/{sid}/posts/{pid}/category",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   std::optional<std::string> category;
                   if (const auto* value = body.if_contains("category_id");
                       value != nullptr && value->is_string()) {
                       category = std::string{value->get_string()};
                   }
                   co_return http::make_json(http::status::ok,
                                             post_json(co_await set_post_category(
                                                 pool, actor, p.at("sid"), p.at("pid"), category)));
               });

    // ---- board categories --------------------------------------------------------

    routes.add(http::verb::get, "/api/v1/spaces/{sid}/board-categories",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   json::array out;
                   for (const auto& category : co_await list_categories(pool, actor, p.at("sid"))) {
                       out.push_back(
                           json::object{{"id", category.id},
                                        {"parent_id", category.parent_id.has_value()
                                                          ? json::value{*category.parent_id}
                                                          : json::value{}},
                                        {"name", category.name},
                                        {"position", category.position},
                                        {"thread_count", category.thread_count}});
                   }
                   // can_manage drives the plus-symbol affordance even on an
                   // empty board, where no post carries an owner can_* flag.
                   const bool can_manage =
                       (co_await role_on_space(pool, actor, p.at("sid"))) >= access_role::owner ||
                       actor.role == "admin";
                   co_return http::make_json(
                       http::status::ok,
                       json::object{{"categories", std::move(out)},
                                    {"can_manage", can_manage},
                                    {"general_label", co_await general_label(pool, p.at("sid"))}});
               });

    // Rename the uncategorized tab's label (owner or admin). The threads stay
    // uncategorized — only the name changes.
    routes.add(http::verb::patch, "/api/v1/spaces/{sid}/board-general",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   const auto label = co_await rename_general_label(
                       pool, actor, p.at("sid"), http::require_string(body, "name"));
                   co_return http::make_json(http::status::ok,
                                             json::object{{"general_label", label}});
               });

    routes.add(http::verb::post, "/api/v1/spaces/{sid}/board-categories",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   std::optional<std::string> parent;
                   if (const auto* value = body.if_contains("parent_id");
                       value != nullptr && value->is_string()) {
                       parent = std::string{value->get_string()};
                   }
                   const auto category = co_await create_category(
                       pool, actor, p.at("sid"), http::require_string(body, "name"), parent);
                   co_return http::make_json(
                       http::status::created,
                       json::object{{"id", category.id},
                                    {"parent_id", category.parent_id.has_value()
                                                      ? json::value{*category.parent_id}
                                                      : json::value{}},
                                    {"name", category.name},
                                    {"position", category.position},
                                    {"thread_count", category.thread_count}});
               });

    routes.add(http::verb::patch, "/api/v1/spaces/{sid}/board-categories/{cid}",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   const auto category = co_await rename_category(
                       pool, actor, p.at("sid"), p.at("cid"), http::require_string(body, "name"));
                   co_return http::make_json(
                       http::status::ok,
                       json::object{{"id", category.id},
                                    {"parent_id", category.parent_id.has_value()
                                                      ? json::value{*category.parent_id}
                                                      : json::value{}},
                                    {"name", category.name},
                                    {"position", category.position},
                                    {"thread_count", category.thread_count}});
               });

    routes.add(http::verb::delete_, "/api/v1/spaces/{sid}/board-categories/{cid}",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   co_await delete_category(pool, actor, p.at("sid"), p.at("cid"));
                   response res{http::status::no_content, 11};
                   res.prepare_payload();
                   co_return res;
               });

} // wire_board_routes

} // namespace ether::sync
