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
#include <ether/sync/recipes_bundle.hpp>
#include <ether/sync/repo.hpp>
#include <ether/sync/scraper.hpp>

namespace ether::sync {

void wire_recipes_routes(http::router& routes, db::pool& pool, store::store& storage) {
    // ---- recipe book spaces: recipes, books, scraping -------------------------

    const auto json_list = [](const std::vector<std::string>& items) {
        json::array out;
        for (const auto& item : items) {
            out.push_back(json::value{item});
        }
        return out;
    };

    const auto nutrition_json = [](const std::vector<std::pair<std::string, std::string>>& rows) {
        json::array out;
        for (const auto& [label, value] : rows) {
            out.push_back(json::object{{"label", label}, {"value", value}});
        }
        return out;
    };

    auto recipe_json = [json_list, nutrition_json](const recipe& r) {
        json::object out{{"id", r.id},
                         {"title", r.title},
                         {"description", r.description},
                         {"ingredients", json_list(r.ingredients)},
                         {"steps", json_list(r.steps)},
                         {"tags", json_list(r.tags)},
                         {"book_ids", json_list(r.book_ids)},
                         {"servings", r.servings},
                         {"source_url", r.source_url},
                         {"image_urls", json_list(r.image_urls)},
                         {"nutrition", nutrition_json(r.nutrition)},
                         {"author", r.author},
                         {"created_at", r.created_at},
                         {"can_delete", r.can_delete},
                         {"can_edit", r.can_edit}};
        out["prep_minutes"] =
            r.prep_minutes.has_value() ? json::value{*r.prep_minutes} : json::value{};
        out["cook_minutes"] =
            r.cook_minutes.has_value() ? json::value{*r.cook_minutes} : json::value{};
        return out;
    };

    const auto string_list_from = [](const json::object& body, const char* key,
                                     std::vector<std::string>& out) {
        const auto* value = body.if_contains(key);
        if (value == nullptr || !value->is_array()) {
            return;
        }
        for (const auto& item : value->as_array()) {
            if (item.is_string()) {
                out.push_back(std::string{item.as_string()});
            }
        }
    };

    const auto recipe_input_from = [&string_list_from](const json::object& body) -> recipe_input {
        recipe_input input;
        string_list_from(body, "book_ids", input.book_ids);
        if (const auto* value = body.if_contains("description");
            value != nullptr && value->is_string()) {
            input.description = std::string{value->get_string()};
        }
        string_list_from(body, "ingredients", input.ingredients);
        string_list_from(body, "steps", input.steps);
        string_list_from(body, "tags", input.tags);
        if (const auto* value = body.if_contains("servings");
            value != nullptr && value->is_string()) {
            input.servings = std::string{value->get_string()};
        }
        const auto minutes = [&body](const char* key) -> std::optional<int> {
            const auto* value = body.if_contains(key);
            if (value == nullptr || !value->is_int64() || value->as_int64() <= 0 ||
                value->as_int64() > 100000) {
                return std::nullopt;
            }
            return static_cast<int>(value->as_int64());
        };
        input.prep_minutes = minutes("prep_minutes");
        input.cook_minutes = minutes("cook_minutes");
        if (const auto* value = body.if_contains("source_url");
            value != nullptr && value->is_string()) {
            input.source_url = std::string{value->get_string()};
        }
        string_list_from(body, "image_urls", input.image_urls);
        const auto* nutrition = body.if_contains("nutrition");
        if (nutrition != nullptr && nutrition->is_array()) {
            for (const auto& item : nutrition->as_array()) {
                if (!item.is_object()) {
                    continue;
                }
                const auto& obj = item.as_object();
                const auto* label = obj.if_contains("label");
                const auto* value = obj.if_contains("value");
                if (label != nullptr && value != nullptr && label->is_string() &&
                    value->is_string()) {
                    input.nutrition.emplace_back(std::string{label->get_string()},
                                                 std::string{value->get_string()});
                }
            }
        }
        return input;
    };

    routes.add(http::verb::get, "/api/v1/spaces/{sid}/recipes",
               [&pool, recipe_json](const request& req,
                                    const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   std::string q, tag, book;
                   if (const auto value = query_param(req, "q"); value.has_value()) {
                       q = *value;
                   }
                   if (const auto value = query_param(req, "tag"); value.has_value()) {
                       tag = *value;
                   }
                   if (const auto value = query_param(req, "book"); value.has_value()) {
                       book = *value;
                   }
                   json::array out;
                   for (const auto& r :
                        co_await list_recipes(pool, actor, p.at("sid"), q, tag, book, 500)) {
                       out.push_back(recipe_json(r));
                   }
                   co_return http::make_json(http::status::ok, out);
               });

    routes.add(http::verb::post, "/api/v1/spaces/{sid}/recipes",
               [&pool, recipe_json, recipe_input_from](
                   const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   recipe_input input = recipe_input_from(body);
                   input.title = http::require_string(body, "title");
                   co_return http::make_json(
                       http::status::created,
                       recipe_json(co_await create_recipe(pool, actor, p.at("sid"), input)));
               });

    // Bundle import/export: literal segments before /{rid}, which would
    // otherwise swallow them by registration order.
    routes.add(
        http::verb::get, "/api/v1/spaces/{sid}/recipes/export",
        [&pool, &storage](const request& req, const params& p) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            co_return co_await recipes_bundle::export_zip(pool, storage, actor, p.at("sid"),
                                                          "ether");
        });

    routes.add(
        http::verb::post, "/api/v1/spaces/{sid}/recipes/import",
        [&pool, &storage](const request& req, const params& p) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            const auto report = co_await recipes_bundle::import_zip(
                pool, storage, actor, p.at("sid"),
                std::as_bytes(std::span{req.body().data(), req.body().size()}));
            json::array skipped;
            for (const auto& title : report.skipped) {
                skipped.emplace_back(title);
            }
            json::array failed;
            for (const auto& [title, error] : report.failed) {
                failed.emplace_back(json::object{{"title", title}, {"error", error}});
            }
            co_return http::make_json(http::status::ok,
                                      json::object{{"format", report.format},
                                                   {"imported", report.imported},
                                                   {"images", report.images},
                                                   {"skipped", std::move(skipped)},
                                                   {"failed", std::move(failed)}});
        });

    routes.add(http::verb::get, "/api/v1/spaces/{sid}/recipes/{rid}",
               [&pool, recipe_json](const request& req,
                                    const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   co_return http::make_json(
                       http::status::ok,
                       recipe_json(co_await get_recipe(pool, actor, p.at("sid"), p.at("rid"))));
               });

    routes.add(http::verb::put, "/api/v1/spaces/{sid}/recipes/{rid}",
               [&pool, &storage, recipe_json, recipe_input_from](
                   const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   recipe_input input = recipe_input_from(body);
                   input.title = http::require_string(body, "title");
                   co_return http::make_json(
                       http::status::ok,
                       recipe_json(co_await update_recipe(pool, storage, actor, p.at("sid"),
                                                          p.at("rid"), input)));
               });

    routes.add(
        http::verb::delete_, "/api/v1/spaces/{sid}/recipes/{rid}",
        [&pool, &storage](const request& req, const params& p) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            co_await delete_recipe(pool, storage, actor, p.at("sid"), p.at("rid"));
            response res{http::status::no_content, 11};
            res.prepare_payload();
            co_return res;
        });

    routes.add(
        http::verb::post, "/api/v1/spaces/{sid}/recipe-images",
        [&pool, &storage](const request& req, const params& p) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            std::string mime{req[http::field::content_type]};
            if (const auto semicolon = mime.find(';'); semicolon != std::string::npos) {
                mime.resize(semicolon);
            }
            const auto image = co_await upload_recipe_image(
                pool, storage, actor, p.at("sid"), mime,
                store::as_bytes(std::string_view{req.body().data(), req.body().size()}));
            co_return http::make_json(
                http::status::created,
                json::object{{"id", image.id},
                             {"mime", image.mime},
                             {"size", image.size},
                             {"url", "/api/v1/spaces/" + std::string{p.at("sid")} +
                                         "/recipe-images/" + image.id}});
        });

    // Paste-an-image-link: download remote bytes first, then store like an
    // upload — hotlinks rot, a stored recipe must not.
    routes.add(
        http::verb::post, "/api/v1/spaces/{sid}/recipe-images/fetch",
        [&pool, &storage](const request& req, const params& p) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            const auto body = http::require_object(req);
            const auto url = http::require_string(body, "url");
            const auto image =
                co_await fetch_recipe_image_to_space(pool, storage, actor, p.at("sid"), url);
            co_return http::make_json(
                http::status::created,
                json::object{{"id", image.id},
                             {"mime", image.mime},
                             {"size", image.size},
                             {"url", "/api/v1/spaces/" + std::string{p.at("sid")} +
                                         "/recipe-images/" + image.id}});
        });

    routes.add(
        http::verb::get, "/api/v1/spaces/{sid}/recipe-images/{iid}",
        [&pool, &storage](const request& req, const params& p) -> http::net::awaitable<response> {
            // <img> tags cannot send headers; the token rides in the query.
            std::optional<std::string> bearer = auth::bearer_token(req);
            if (!bearer.has_value()) {
                bearer = query_param(req, "token");
            }
            const auto actor = co_await auth::resolve_session(pool, bearer.value_or(""));
            if (!actor.has_value()) {
                co_return http::make_problem(http::status::unauthorized, "Missing bearer token");
            }
            const auto content =
                co_await recipe_image_content(pool, storage, *actor, p.at("sid"), p.at("iid"));
            response res{http::status::ok, 11};
            res.set(http::field::content_type, content.mime);
            res.body().assign(reinterpret_cast<const char*>(content.bytes.data()),
                              content.bytes.size());
            res.prepare_payload();
            co_return res;
        });

    routes.add(
        http::verb::get, "/api/v1/spaces/{sid}/recipe-images/{iid}/thumb",
        [&pool, &storage](const request& req, const params& p) -> http::net::awaitable<response> {
            // Media elements cannot send headers: the token rides in the query string.
            std::optional<std::string> bearer = auth::bearer_token(req);
            if (!bearer.has_value()) {
                bearer = query_param(req, "token");
            }
            const auto actor = co_await auth::resolve_session(pool, bearer.value_or(""));
            if (!actor.has_value()) {
                co_return http::make_problem(http::status::unauthorized, "Missing bearer token");
            }
            std::int64_t size_raw = query_int(req, "size", 256);
            const auto thumb = co_await recipe_image_thumb(pool, storage, *actor, p.at("sid"),
                                                           p.at("iid"), static_cast<int>(size_raw));
            response res{http::status::ok, 11};
            res.set(http::field::content_type, thumb.mime);
            res.set(http::field::cache_control, "private, max-age=86400");
            res.body().assign(reinterpret_cast<const char*>(thumb.bytes.data()),
                              thumb.bytes.size());
            res.prepare_payload();
            co_return res;
        });

    routes.add(
        http::verb::post, "/api/v1/spaces/{sid}/recipes/scrape",
        [&pool, &storage, recipe_json,
         recipe_input_from](const request& req, const params& p) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            const auto body = http::require_object(req);
            const auto url = http::require_string(body, "url");
            const auto scraped = co_await scrape_recipe(url);
            if (!scraped.found) {
                co_return http::make_problem(http::status::unprocessable_entity,
                                             "Could not scrape a recipe", scraped.error);
            }
            recipe_input input = recipe_input_from(body);
            input.title = scraped.title;
            input.ingredients = scraped.ingredients;
            input.steps = scraped.steps;
            input.servings = scraped.servings;
            if (scraped.prep_minutes > 0) {
                input.prep_minutes = scraped.prep_minutes;
            }
            if (scraped.cook_minutes > 0) {
                input.cook_minutes = scraped.cook_minutes;
            }
            input.source_url = std::string{url};
            input.image_urls = scraped.image_urls;
            input.nutrition = scraped.nutrition;
            for (auto& tag : scraped.tags) {
                // Keywords arrive free-form: split on commas, normalize.
                std::string lower_tag;
                for (const char c : tag) {
                    if (c == ',') {
                        if (!lower_tag.empty()) {
                            input.tags.push_back(lower_tag);
                            lower_tag.clear();
                        }
                    } else if (std::isalnum(static_cast<unsigned char>(c)) || c == ' ' ||
                               c == '-') {
                        lower_tag.push_back(
                            static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
                    }
                }
                if (!lower_tag.empty()) {
                    input.tags.push_back(lower_tag);
                }
            }
            input.tags.erase(std::unique(input.tags.begin(), input.tags.end()), input.tags.end());
            if (input.tags.size() > 20) {
                input.tags.resize(20);
            }
            // Recipe-site CDNs routinely block browser hotlinks: pull distinct
            // pictures into the space so they always render. Candidates are
            // validated (a real decodable image, not a lazy-load spacer) and
            // de-duplicated by content hash; size variants of one photo have
            // already collapsed at scrape time. External links remain only
            // when nothing could be downloaded — a stored recipe always
            // outlives a hotlink-blocked URL.
            constexpr std::size_t kCandidates = 6;
            constexpr std::size_t kKeep = 3;
            std::vector<std::string> stored;
            std::vector<std::string> hashes;
            for (std::size_t i = 0;
                 i < input.image_urls.size() && i < kCandidates && stored.size() < kKeep; i++) {
                const auto fetched = co_await fetch_recipe_image(input.image_urls[i]);
                if (!fetched.has_value() ||
                    !usable_recipe_image(fetched->mime,
                                         store::as_bytes(std::string_view{fetched->bytes}))) {
                    continue;
                }
                const std::string hash =
                    store::hash_hex(store::as_bytes(std::string_view{fetched->bytes}));
                if (std::find(hashes.begin(), hashes.end(), hash) != hashes.end()) {
                    continue; // the same bytes behind a different URL
                }
                try {
                    const auto image = co_await upload_recipe_image(
                        pool, storage, actor, p.at("sid"), fetched->mime,
                        store::as_bytes(std::string_view{fetched->bytes}));
                    hashes.push_back(hash);
                    stored.push_back("/api/v1/spaces/" + std::string{p.at("sid")} +
                                     "/recipe-images/" + image.id);
                } catch (const http::http_error&) {
                    // too big for the space or unsupported: this candidate is
                    // dropped — a broken link would be no better
                }
            }
            input.image_urls = stored.empty()
                                   ? scraped.image_urls // nothing re-hosted: keep the links
                                   : std::move(stored);
            co_return http::make_json(http::status::created, recipe_json(co_await create_recipe(
                                                                 pool, actor, p.at("sid"), input)));
        });

    routes.add(http::verb::get, "/api/v1/spaces/{sid}/recipe-books",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   json::array out;
                   for (const auto& book : co_await list_recipe_books(pool, actor, p.at("sid"))) {
                       out.push_back(json::object{
                           {"id", book.id}, {"name", book.name}, {"recipes", book.recipes}});
                   }
                   co_return http::make_json(http::status::ok, out);
               });

    routes.add(http::verb::get, "/api/v1/spaces/{sid}/recipe-tags",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   json::array out;
                   for (const auto& usage : co_await list_recipe_tags(pool, actor, p.at("sid"))) {
                       out.push_back(json::object{{"tag", usage.tag}, {"recipes", usage.recipes}});
                   }
                   co_return http::make_json(http::status::ok, out);
               });

    routes.add(http::verb::post, "/api/v1/spaces/{sid}/recipe-tags/rename",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   const auto affected = co_await rename_recipe_tag(
                       pool, actor, p.at("sid"), http::require_string(body, "from"),
                       http::require_string(body, "to"));
                   co_return http::make_json(http::status::ok, json::object{{"renamed", affected}});
               });

    routes.add(http::verb::post, "/api/v1/spaces/{sid}/recipe-tags/delete",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   const auto affected = co_await delete_recipe_tag(
                       pool, actor, p.at("sid"), http::require_string(body, "tag"));
                   co_return http::make_json(http::status::ok, json::object{{"deleted", affected}});
               });

    routes.add(
        http::verb::post, "/api/v1/spaces/{sid}/recipe-books",
        [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            const auto body = http::require_object(req);
            const auto book = co_await create_recipe_book(pool, actor, p.at("sid"),
                                                          http::require_string(body, "name"));
            co_return http::make_json(
                http::status::created,
                json::object{{"id", book.id}, {"name", book.name}, {"recipes", book.recipes}});
        });

} // wire_recipes_routes

} // namespace ether::sync
