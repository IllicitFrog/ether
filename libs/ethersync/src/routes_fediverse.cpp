// Fediverse citizen routes. This file owns two distinct audiences:
//   * the signed-in user surface (/api/v1/fediverse/identity) — request and
//     status, vault-style;
//   * admin approvals (/api/v1/admin/fediverse/actors) — the pending-users
//     pattern, with an audit entry per decision.
// The open-world endpoints (WebFinger, actor documents, inbox, media) mount
// later in this file, ahead of the SPA catch-alls; they are signature-gated,
// never bearer-gated.
#include "routes_detail.hpp"

#include <ether/auth/http.hpp>
#include <ether/http/json.hpp>
#include <ether/http/problem.hpp>
#include <ether/sync/httpsig.hpp>
#include <ether/sync/repo.hpp>

#include <boost/json.hpp>

namespace ether::sync {

namespace http = ether::http;
namespace json = boost::json;

namespace {

json::object actor_json(const fediverse_actor& actor) {
    return json::object{{"id", actor.id},
                        {"user_id", actor.user_id},
                        {"username", actor.username},
                        {"handle", actor.handle},
                        {"state", actor.state},
                        {"note", actor.note},
                        {"requested_at", actor.requested_at}};
}

} // namespace

void wire_fediverse_routes(http::router& routes, db::pool& pool, store::store&,
                           const fediverse_config& cfg) {
    auto require_admin = [&pool](const request& req) -> http::net::awaitable<auth::user> {
        const auto actor = co_await auth::require_user(pool, req);
        if (actor.role != "admin") {
            throw http::http_error{http::status::forbidden, "Forbidden", "admin role required"};
        }
        co_return actor;
    };

    auto record_audit = [&pool](const auth::user& admin, std::string action, std::string target,
                                const json::object& detail = {}) -> http::net::awaitable<void> {
        co_await pool.query("INSERT INTO audit_log (actor_id, actor, action, target, detail) "
                            "VALUES ($1::uuid, $2, $3, $4, $5::jsonb)",
                            {admin.id, admin.username, std::move(action), std::move(target),
                             json::serialize(detail)});
        co_return;
    };

    // ---- signed-in surface -----------------------------------------------------

    // Status is a 200-with-state shape, not 404: "never requested" is the
    // normal first visit of the view, not an error to handle around.
    routes.add(http::verb::get, "/api/v1/fediverse/identity",
               [&pool, cfg](const http::request& req,
                            const params&) -> http::net::awaitable<http::response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto identity = co_await fediverse_identity(pool, actor);
                   json::object out{{"enabled", cfg.enabled},
                                    {"domain", cfg.domain},
                                    {"state", identity.has_value() ? identity->state : "none"}};
                   if (identity.has_value()) {
                       out["id"] = identity->id;
                       out["handle"] = identity->handle;
                       out["note"] = identity->note;
                       out["requested_at"] = identity->requested_at;
                   }
                   co_return http::make_json(http::status::ok, out);
               });

    routes.add(http::verb::post, "/api/v1/fediverse/identity",
               [&pool, cfg](const http::request& req,
                            const params&) -> http::net::awaitable<http::response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto created = co_await request_fediverse_actor(pool, actor, cfg.domain);
                   co_return http::make_json(http::status::created, actor_json(created));
               });

    // ---- admin approvals ---------------------------------------------------------

    routes.add(http::verb::get, "/api/v1/admin/fediverse/actors",
               [&pool, &require_admin](const http::request& req,
                                       const params&) -> http::net::awaitable<http::response> {
                   (void)co_await require_admin(req);
                   const std::string state{query_param(req, "state").value_or("pending")};
                   const auto actors = co_await list_fediverse_actors(pool, state);
                   json::array out;
                   for (const auto& actor : actors) {
                       out.push_back(actor_json(actor));
                   }
                   co_return http::make_json(http::status::ok, out);
               });

    routes.add(http::verb::patch, "/api/v1/admin/fediverse/actors/{aid}",
               [&pool, &require_admin, &record_audit](const http::request& req, const params& p)
                   -> http::net::awaitable<http::response> {
                   const auto admin = co_await require_admin(req);
                   const auto body = http::require_object(req);
                   const auto* state = body.if_contains("state");
                   if (state == nullptr || !state->is_string() ||
                       (state->as_string() != "approved" && state->as_string() != "rejected")) {
                       co_return http::make_problem(http::status::bad_request, "Invalid request",
                                                    "state must be approved or rejected");
                   }
                   std::string note;
                   if (const auto* n = body.if_contains("note"); n != nullptr && n->is_string()) {
                       note = std::string{n->as_string()};
                   }
                   const auto decided = co_await decide_fediverse_actor(
                       pool, p.at("aid"), state->as_string() == "approved", note);
                   co_await record_audit(admin, "admin.fediverse.actor", decided.handle,
                                         json::object{{"state", decided.state}});
                   co_return http::make_json(http::status::ok, actor_json(decided));
               });
}

} // namespace ether::sync
