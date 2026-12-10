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

void wire_calendar_routes(http::router& routes, db::pool& pool) {
    // ---- calendar spaces: events & date polls ---------------------------------

    auto event_json = [](const calendar_event& ev) {
        json::object out{{"id", ev.id},
                         {"title", ev.title},
                         {"description", ev.description},
                         {"starts_at", ev.starts_at},
                         {"all_day", ev.all_day},
                         {"author_email", ev.author_email},
                         {"created_at", ev.created_at},
                         {"can_delete", ev.can_delete}};
        out["ends_at"] = ev.ends_at.has_value() ? json::value{*ev.ends_at} : json::value{};
        return out;
    };

    auto poll_json = [](const calendar_poll& poll) {
        json::array options;
        for (const auto& option : poll.options) {
            json::array voters;
            for (const auto& voter : option.voters) {
                voters.push_back(json::value{voter});
            }
            options.push_back(json::object{
                {"id", option.id}, {"date", option.date}, {"voters", std::move(voters)}});
        }
        return json::object{{"id", poll.id},
                            {"question", poll.question},
                            {"author_email", poll.author_email},
                            {"created_at", poll.created_at},
                            {"closed", poll.closed},
                            {"can_delete", poll.can_delete},
                            {"options", std::move(options)}};
    };

    routes.add(
        http::verb::get, "/api/v1/spaces/{sid}/calendar/events",
        [&pool, event_json](const request& req, const params& p) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            json::array out;
            for (const auto& ev : co_await list_events(pool, actor, p.at("sid"))) {
                out.push_back(event_json(ev));
            }
            co_return http::make_json(http::status::ok, out);
        });

    routes.add(
        http::verb::post, "/api/v1/spaces/{sid}/calendar/events",
        [&pool, event_json](const request& req, const params& p) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            const auto body = http::require_object(req);
            std::optional<std::string> ends_at;
            if (const auto* value = body.if_contains("ends_at");
                value != nullptr && value->is_string() && !value->get_string().empty()) {
                ends_at = std::string{value->get_string()};
            }
            bool all_day = false;
            if (const auto* value = body.if_contains("all_day"); value != nullptr) {
                all_day = value->is_bool() && value->as_bool();
            }
            std::string description;
            if (const auto* value = body.if_contains("description");
                value != nullptr && value->is_string()) {
                description = std::string{value->get_string()};
            }
            co_return http::make_json(
                http::status::created,
                event_json(co_await create_event(
                    pool, actor, p.at("sid"), http::require_string(body, "title"), description,
                    http::require_string(body, "starts_at"), ends_at, all_day)));
        });

    routes.add(http::verb::delete_, "/api/v1/spaces/{sid}/calendar/events/{eid}",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   co_await delete_event(pool, actor, p.at("sid"), p.at("eid"));
                   response res{http::status::no_content, 11};
                   res.prepare_payload();
                   co_return res;
               });

    routes.add(
        http::verb::get, "/api/v1/spaces/{sid}/calendar/polls",
        [&pool, poll_json](const request& req, const params& p) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            json::array out;
            for (const auto& poll : co_await list_polls(pool, actor, p.at("sid"))) {
                out.push_back(poll_json(poll));
            }
            co_return http::make_json(http::status::ok, out);
        });

    routes.add(
        http::verb::post, "/api/v1/spaces/{sid}/calendar/polls",
        [&pool, poll_json](const request& req, const params& p) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            const auto body = http::require_object(req);
            std::vector<std::string> dates;
            if (const auto* value = body.if_contains("dates");
                value != nullptr && value->is_array()) {
                for (const auto& date : value->as_array()) {
                    if (date.is_string()) {
                        dates.push_back(std::string{date.as_string()});
                    }
                }
            }
            co_return http::make_json(
                http::status::created,
                poll_json(co_await create_poll(pool, actor, p.at("sid"),
                                               http::require_string(body, "question"), dates)));
        });

    routes.add(http::verb::delete_, "/api/v1/spaces/{sid}/calendar/polls/{pid}",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   co_await delete_poll(pool, actor, p.at("sid"), p.at("pid"));
                   response res{http::status::no_content, 11};
                   res.prepare_payload();
                   co_return res;
               });

    routes.add(http::verb::post, "/api/v1/spaces/{sid}/calendar/polls/{pid}/votes",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   std::vector<std::string> option_ids;
                   if (const auto* value = body.if_contains("option_ids");
                       value != nullptr && value->is_array()) {
                       for (const auto& id : value->as_array()) {
                           if (id.is_string()) {
                               option_ids.push_back(std::string{id.as_string()});
                           }
                       }
                   }
                   co_await set_poll_votes(pool, actor, p.at("sid"), p.at("pid"), option_ids);
                   response res{http::status::no_content, 11};
                   res.prepare_payload();
                   co_return res;
               });

    routes.add(http::verb::patch, "/api/v1/spaces/{sid}/calendar/polls/{pid}",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   const auto* closed = body.if_contains("closed");
                   if (closed == nullptr || !closed->is_bool()) {
                       co_return http::make_problem(http::status::bad_request, "Invalid request",
                                                    "closed must be a boolean");
                   }
                   co_await set_poll_closed(pool, actor, p.at("sid"), p.at("pid"),
                                            closed->as_bool());
                   co_return http::make_json(http::status::ok, json::object{{"ok", true}});
               });

} // wire_calendar_routes

} // namespace ether::sync
