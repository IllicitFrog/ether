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

namespace {

// Both chunk probes answer for content the caller can read: some live
// version of a viewable node references the chunk (owner, user or group
// grant, node-scoped or space-wide) — an unscoped answer would be a
// server-wide "who holds this file" oracle.
net::awaitable<bool> readable_chunk(db::pool& pool, const std::string& actor_id,
                                    const std::string& hash_hex) {
    auto known = co_await pool.query(
        "SELECT 1 FROM chunk_refs cr "
        "JOIN versions v ON v.id = cr.version_id "
        "JOIN nodes n ON n.id = v.node_id "
        "JOIN spaces s ON s.id = n.space_id AND s.deleted_at IS NULL "
        "WHERE cr.chunk_id = decode($1, 'hex') "
        "AND (s.owner_id = $2::uuid "
        "  OR EXISTS (SELECT 1 FROM grants g "
        "             WHERE g.space_id = s.id "
        "               AND (g.node_id IS NULL OR g.node_id = n.id) "
        "               AND ((g.principal_type = 'user' AND g.principal_id = $2::uuid) "
        "                 OR (g.principal_type = 'group' AND g.principal_id IN "
        "                     (SELECT group_id FROM group_members "
        "                      WHERE user_id = $2::uuid))))) "
        "LIMIT 1",
        {hash_hex, actor_id});
    co_return !known.rows.empty();
}

} // namespace

void wire_collab_routes(http::router& routes, db::pool& pool, store::store& storage) {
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
                   const auto role = http::require_string(body, "role");
                   // principal (username) remains for legacy callers; user_id is the
                   // preferred form.
                   if (const auto* id = body.if_contains("user_id");
                       id != nullptr && id->is_string()) {
                       co_return http::make_json(
                           http::status::created,
                           grant_json(co_await create_grant_for_user_id(
                               pool, actor, node_id, sid, std::string{id->as_string()}, role)));
                   }
                   const auto principal_type = http::require_string(body, "principal_type");
                   const auto principal = http::require_string(body, "principal");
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
                                                     {"owner", group.owner_name},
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

    // Ownership handover: groups direct (owner -> current member).
    routes.add(http::verb::post, "/api/v1/groups/{gid}/transfer",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   co_await transfer_group(
                       pool, actor, p.at("gid"),
                       http::require_string(http::require_object(req), "user_id"));
                   co_return http::make_json(http::status::ok, json::object{{"ok", true}});
               });

    // Spaces: two-phase. The owner offers, the recipient accepts — storage
    // billing follows ownership, so the swap is consent-gated.
    routes.add(http::verb::post, "/api/v1/spaces/{sid}/transfer",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   co_await offer_space_ownership(
                       pool, actor, p.at("sid"),
                       http::require_string(http::require_object(req), "user_id"));
                   co_return http::make_json(http::status::ok, json::object{{"ok", true}});
               });

    routes.add(http::verb::post, "/api/v1/spaces/{sid}/transfer/accept",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   co_await accept_space_ownership(pool, actor, p.at("sid"));
                   co_return http::make_json(http::status::ok, json::object{{"ok", true}});
               });

    routes.add(http::verb::post, "/api/v1/spaces/{sid}/transfer/decline",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   co_await decline_space_ownership(pool, actor, p.at("sid"));
                   co_return http::make_json(http::status::ok, json::object{{"ok", true}});
               });

    routes.add(http::verb::delete_, "/api/v1/spaces/{sid}/transfer",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   co_await cancel_space_ownership(pool, actor, p.at("sid"));
                   response res{http::status::no_content, 11};
                   res.prepare_payload();
                   co_return res;
               });

    routes.add(http::verb::get, "/api/v1/ownership/transfers",
               [&pool](const request& req, const params&) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto transfers = co_await list_space_transfers(pool, actor);
                   json::array incoming;
                   for (const auto& offer : transfers.incoming) {
                       incoming.push_back(json::object{{"space_id", offer.space_id},
                                                       {"space_name", offer.space_name},
                                                       {"from", offer.from_username},
                                                       {"created_at", offer.created_at}});
                   }
                   json::array outgoing;
                   for (const auto& offer : transfers.outgoing) {
                       outgoing.push_back(json::object{{"space_id", offer.space_id},
                                                       {"space_name", offer.space_name},
                                                       {"to", offer.to_username},
                                                       {"created_at", offer.created_at}});
                   }
                   co_return http::make_json(http::status::ok,
                                             json::object{{"incoming", std::move(incoming)},
                                                          {"outgoing", std::move(outgoing)}});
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
                   // user_id covers local users and federation shadows alike;
                   // username remains for legacy callers (local only).
                   group_member_info member;
                   if (const auto* id = body.if_contains("user_id");
                       id != nullptr && id->is_string()) {
                       member = co_await add_group_member_by_id(pool, actor, p.at("gid"),
                                                                std::string{id->as_string()});
                   } else {
                       member = co_await add_group_member(pool, actor, p.at("gid"),
                                                          http::require_string(body, "username"));
                   }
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

    // Cheap upload-skip probe, scoped to content the caller can read: an
    // unscoped one would be a server-wide "who holds this file" oracle.
    routes.add(http::verb::head, "/api/v1/chunks/{hash}",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   response res{(co_await readable_chunk(pool, actor.id, p.at("hash")))
                                    ? http::status::ok
                                    : http::status::not_found,
                                11};
                   res.prepare_payload();
                   co_return res;
               });

    // Byte re-serve behind the same gate: the cross-federation relay walks the
    // origin's viewer-gated node hash list and pulls chunks one at a time, so
    // a multi-gigabyte file never buffers whole on either side.
    routes.add(
        http::verb::get, "/api/v1/chunks/{hash}",
        [&pool, &storage](const request& req, const params& p) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            if (!(co_await readable_chunk(pool, actor.id, p.at("hash")))) {
                co_return http::make_problem(http::status::not_found, "Unknown chunk");
            }
            std::vector<std::byte> chunk;
            try {
                chunk = co_await storage.get(p.at("hash"));
            } catch (const std::runtime_error&) {
                // GC can win the race between the gate check and the
                // fetch; a vanished object is a miss, not a fault.
                co_return http::make_problem(http::status::not_found, "Unknown chunk");
            }
            response res{http::status::ok, 11};
            res.set(http::field::content_type, "application/octet-stream");
            res.body().assign(reinterpret_cast<const char*>(chunk.data()), chunk.size());
            res.prepare_payload();
            co_return res;
        });

} // wire_collab_routes

} // namespace ether::sync
