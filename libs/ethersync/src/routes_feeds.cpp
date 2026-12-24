// Rss space routes: feeds and their merged news timeline.
#include "routes_detail.hpp"

#include <ether/auth/http.hpp>
#include <ether/http/json.hpp>
#include <ether/http/problem.hpp>

namespace ether::sync {

void wire_feeds_routes(http::router& routes, db::pool& pool) {
    const auto feed_json = [](const feed& f) {
        return json::object{{"id", f.id},
                            {"url", f.url},
                            {"title", f.title},
                            {"last_error", f.last_error},
                            {"last_fetched_at", f.last_fetched_at},
                            {"can_edit", f.can_edit}};
    };

    const auto item_json = [](const feed_item& i) {
        return json::object{{"id", i.id},
                            {"feed_id", i.feed_id},
                            {"feed_title", i.feed_title},
                            {"title", i.title},
                            {"link", i.link},
                            {"author", i.author},
                            {"summary", i.summary},
                            {"published_at", i.published_at},
                            {"read", i.read}};
    };

    routes.add(
        http::verb::get, "/api/v1/spaces/{sid}/feeds",
        [&pool, &feed_json](const request& req, const params& p) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            const auto listing = co_await list_feeds(pool, actor, p.at("sid"));
            json::array rows;
            for (const auto& f : listing.feeds) {
                rows.push_back(feed_json(f));
            }
            co_return http::make_json(
                http::status::ok,
                json::object{{"feeds", std::move(rows)}, {"can_edit", listing.can_edit}});
        });

    routes.add(
        http::verb::post, "/api/v1/spaces/{sid}/feeds",
        [&pool, &feed_json](const request& req, const params& p) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            const auto body = http::require_object(req);
            const auto feed =
                co_await add_feed(pool, actor, p.at("sid"), http::require_string(body, "url"));
            co_return http::make_json(http::status::created, feed_json(feed));
        });

    routes.add(http::verb::delete_, "/api/v1/spaces/{sid}/feeds/{fid}",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   co_await remove_feed(pool, actor, p.at("sid"), p.at("fid"));
                   response res{http::status::no_content, 11};
                   res.prepare_payload();
                   co_return res;
               });

    routes.add(
        http::verb::post, "/api/v1/spaces/{sid}/feeds/{fid}/refresh",
        [&pool, &feed_json](const request& req, const params& p) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            const auto feed = co_await refresh_feed(pool, actor, p.at("sid"), p.at("fid"));
            co_return http::make_json(http::status::ok, feed_json(feed));
        });

    routes.add(
        http::verb::get, "/api/v1/spaces/{sid}/feed-items",
        [&pool, &item_json](const request& req, const params& p) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            // ?before=<published_at> pages past the newest 100.
            const std::string before{query_param(req, "before").value_or("")};
            const auto items = co_await list_feed_items(pool, actor, p.at("sid"), before);
            json::array out;
            for (const auto& item : items) {
                out.push_back(item_json(item));
            }
            co_return http::make_json(http::status::ok, std::move(out));
        });

    routes.add(http::verb::post, "/api/v1/spaces/{sid}/feed-items/{iid}/read",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   co_await mark_feed_item_read(pool, actor, p.at("sid"), p.at("iid"),
                                                body.at("read").as_bool());
                   response res{http::status::no_content, 11};
                   res.prepare_payload();
                   co_return res;
               });

    routes.add(http::verb::post, "/api/v1/spaces/{sid}/feeds/read-all",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   co_await mark_all_feed_items_read(pool, actor, p.at("sid"));
                   response res{http::status::no_content, 11};
                   res.prepare_payload();
                   co_return res;
               });
}

} // namespace ether::sync
