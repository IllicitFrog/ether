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

    routes.add(
        http::verb::post, "/api/v1/spaces/{sid}/posts",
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
            co_return http::make_json(
                http::status::created,
                post_json(co_await create_post(pool, actor, p.at("sid"), title,
                                               http::require_string(body, "body"), parent, cover)));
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

} // wire_board_routes

} // namespace ether::sync
