// Notes space routes: the cards themselves. The space's discussion area rides
// the board's /posts routes (they are per-space, not per-kind).
#include "routes_detail.hpp"

#include <ether/auth/http.hpp>
#include <ether/http/json.hpp>
#include <ether/http/problem.hpp>

namespace ether::sync {

void wire_notes_routes(http::router& routes, db::pool& pool) {
    const auto note_json = [](const note& n) {
        json::object out{{"id", n.id},
                         {"author", n.author},
                         {"title", n.title},
                         {"created_at", n.created_at},
                         {"updated_at", n.updated_at},
                         {"pinned", n.pinned},
                         {"can_delete", n.can_delete},
                         {"can_edit", n.can_edit},
                         {"can_pin", n.can_pin}};
        json::array lines;
        for (const auto& line : n.lines) {
            lines.push_back(json::object{{"t", line.text}, {"a", line.author}});
        }
        out["lines"] = std::move(lines);
        out["edited_by"] = n.edited_by.has_value() ? json::value{*n.edited_by} : json::value{};
        return out;
    };

    routes.add(
        http::verb::get, "/api/v1/spaces/{sid}/notes",
        [&pool, &note_json](const request& req, const params& p) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            const auto notes = co_await list_notes(pool, actor, p.at("sid"));
            json::array out;
            for (const auto& n : notes) {
                out.push_back(note_json(n));
            }
            co_return http::make_json(http::status::ok, std::move(out));
        });

    // body is optional on both writes: a card can be title-only.
    const auto note_text = [](const json::object& body) {
        std::string text;
        if (const auto* value = body.if_contains("body"); value != nullptr && value->is_string()) {
            text = std::string{value->get_string()};
        }
        return text;
    };

    routes.add(http::verb::post, "/api/v1/spaces/{sid}/notes",
               [&pool, &note_text, &note_json](const request& req,
                                               const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   const auto note =
                       co_await create_note(pool, actor, p.at("sid"),
                                            http::require_string(body, "title"), note_text(body));
                   co_return http::make_json(http::status::created, note_json(note));
               });

    routes.add(http::verb::patch, "/api/v1/spaces/{sid}/notes/{nid}",
               [&pool, &note_text, &note_json](const request& req,
                                               const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   const auto note =
                       co_await update_note(pool, actor, p.at("sid"), p.at("nid"),
                                            http::require_string(body, "title"), note_text(body));
                   co_return http::make_json(http::status::ok, note_json(note));
               });

    routes.add(http::verb::delete_, "/api/v1/spaces/{sid}/notes/{nid}",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   co_await delete_note(pool, actor, p.at("sid"), p.at("nid"));
                   response res{http::status::no_content, 11};
                   res.prepare_payload();
                   co_return res;
               });

    routes.add(
        http::verb::post, "/api/v1/spaces/{sid}/notes/{nid}/pin",
        [&pool, &note_json](const request& req, const params& p) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            const auto body = http::require_object(req);
            const bool pinned = body.at("pinned").as_bool();
            const auto note = co_await pin_note(pool, actor, p.at("sid"), p.at("nid"), pinned);
            co_return http::make_json(http::status::ok, note_json(note));
        });
}

} // namespace ether::sync
