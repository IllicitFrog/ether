// Contacts routes: CRUD over the address-book entities of a contacts space.
// Linking happens through linked_user_id in the body; the autocomplete side
// reuses /api/v1/users and /api/v1/chat/resolve, so no extra route lives here.
#include "routes_detail.hpp"

#include <ether/auth/http.hpp>
#include <ether/http/json.hpp>
#include <ether/http/problem.hpp>

#include <optional>
#include <string>

namespace ether::sync {

void wire_contacts_routes(http::router& routes, db::pool& pool) {
    const auto contact_json = [](const contact& c) {
        json::object out{{"id", c.id},
                         {"name", c.name},
                         {"organization", c.organization},
                         {"address", c.address},
                         {"birthday", c.birthday},
                         {"notes", c.notes},
                         {"author", c.author},
                         {"created_at", c.created_at},
                         {"can_edit", c.can_edit},
                         {"can_delete", c.can_delete}};
        json::array emails;
        for (const auto& email : c.emails) {
            emails.push_back(json::value{email});
        }
        out["emails"] = std::move(emails);
        json::array phones;
        for (const auto& phone : c.phones) {
            phones.push_back(json::value{phone});
        }
        out["phones"] = std::move(phones);
        if (c.linked.has_value()) {
            out["linked"] = json::object{{"id", c.linked->id},
                                         {"username", c.linked->username},
                                         {"domain", c.linked->domain},
                                         {"handle", c.linked->handle},
                                         {"presence", c.linked->presence}};
        } else {
            out["linked"] = json::value{};
        }
        return out;
    };

    const auto string_list_from = [](const json::object& body, const char* key,
                                     std::vector<std::string>& into) {
        const auto* value = body.if_contains(key);
        if (value == nullptr) {
            return;
        }
        if (!value->is_array()) {
            throw http::http_error{http::status::bad_request, "Invalid contact",
                                   std::string{key} + " must be an array of strings"};
        }
        for (const auto& item : value->as_array()) {
            if (!item.is_string()) {
                throw http::http_error{http::status::bad_request, "Invalid contact",
                                       std::string{key} + " must be an array of strings"};
            }
            into.push_back(std::string{item.as_string()});
        }
    };

    const auto contact_input_from = [&](const json::object& body) {
        contact_input input;
        input.name = http::require_string(body, "name");
        const auto text = [&body](const char* key) -> std::string {
            const auto* value = body.if_contains(key);
            return value != nullptr && value->is_string() ? std::string{value->get_string()} : "";
        };
        input.organization = text("organization");
        input.address = text("address");
        input.birthday = text("birthday");
        input.notes = text("notes");
        string_list_from(body, "emails", input.emails);
        string_list_from(body, "phones", input.phones);
        if (const auto* linked = body.if_contains("linked_user_id");
            linked != nullptr && linked->is_string()) {
            input.linked_user_id = std::string{linked->get_string()};
        }
        return input;
    };

    routes.add(http::verb::get, "/api/v1/spaces/{sid}/contacts",
               [&](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   json::array out;
                   for (const auto& c : co_await list_contacts(
                            pool, actor, p.at("sid"), query_param(req, "q").value_or(""))) {
                       out.push_back(contact_json(c));
                   }
                   co_return http::make_json(http::status::ok, out);
               });

    routes.add(http::verb::post, "/api/v1/spaces/{sid}/contacts",
               [&](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto input = contact_input_from(http::require_object(req));
                   co_return http::make_json(
                       http::status::created,
                       contact_json(co_await create_contact(pool, actor, p.at("sid"), input)));
               });

    routes.add(http::verb::get, "/api/v1/spaces/{sid}/contacts/{cid}",
               [&](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   co_return http::make_json(
                       http::status::ok,
                       contact_json(co_await get_contact(pool, actor, p.at("sid"), p.at("cid"))));
               });

    routes.add(http::verb::put, "/api/v1/spaces/{sid}/contacts/{cid}",
               [&](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto input = contact_input_from(http::require_object(req));
                   co_return http::make_json(http::status::ok,
                                             contact_json(co_await update_contact(
                                                 pool, actor, p.at("sid"), p.at("cid"), input)));
               });

    routes.add(http::verb::delete_, "/api/v1/spaces/{sid}/contacts/{cid}",
               [&](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   co_await delete_contact(pool, actor, p.at("sid"), p.at("cid"));
                   response res{http::status::no_content, 11};
                   res.prepare_payload();
                   co_return res;
               });
}

} // namespace ether::sync
