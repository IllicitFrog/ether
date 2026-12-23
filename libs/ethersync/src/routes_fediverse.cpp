// Fediverse citizen routes. Two audiences share this file:
//   * the signed-in user surface (/api/v1/fediverse/identity, follows,
//     timeline, compose) — bearer-gated, vault-style;
//   * admin approvals (/api/v1/admin/fediverse/actors) — the pending-users
//     pattern, with an audit entry per decision;
//   * the open-world endpoints (WebFinger, actor documents, shared inbox,
//     cached media) — signature- or token-gated, never bearer-gated, and
//     mounted BEFORE the SPA catch-alls (router matches in wire order).
#include "routes_detail.hpp"

#include <ether/auth/http.hpp>
#include <ether/http/json.hpp>
#include <ether/http/problem.hpp>
#include <ether/http/rate_limit.hpp>
#include <ether/sync/httpsig.hpp>
#include <ether/sync/repo.hpp>

#include <boost/json.hpp>

#include <cctype>
#include <set>
#include <string_view>

namespace ether::sync {

namespace http = ether::http;
namespace json = boost::json;
namespace net = boost::asio;

namespace {

constexpr const char* kLocalActorColumns =
    "a.id::text, a.user_id::text, COALESCE(u.username, ''), a.handle, a.state, a.note, "
    "a.requested_at::text";

std::string json_string_of(const json::value& value) {
    return value.is_string() ? std::string{value.as_string()} : std::string{};
}

std::string actor_url_for(const fediverse_config& cfg, std::string_view username) {
    return "https://" + cfg.domain + "/users/" + std::string{username};
}

std::string followers_url_for(const fediverse_config& cfg, std::string_view username) {
    return actor_url_for(cfg, username) + "/followers";
}

// Fediverse handles ride the account-name alphabet; anything else in a
// /users/<name> URI is not one of ours.
bool valid_handle(std::string_view text) {
    if (text.empty() || text.size() > 32) {
        return false;
    }
    for (const char c : text) {
        if (!(std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '.' || c == '_' ||
              c == '-')) {
            return false;
        }
    }
    return true;
}

json::object actor_json(const fediverse_actor& actor) {
    return json::object{{"id", actor.id},
                        {"user_id", actor.user_id},
                        {"username", actor.username},
                        {"handle", actor.handle},
                        {"state", actor.state},
                        {"note", actor.note},
                        {"requested_at", actor.requested_at}};
}

json::object timeline_item_json(const fediverse_timeline_item& item) {
    json::array media;
    for (const auto& m : item.media) {
        media.push_back(json::object{{"media_id", m.media_id},
                                     {"mime", m.mime},
                                     {"size", m.size},
                                     {"playback_url", m.playback_url}});
    }
    return json::object{{"id", item.id},
                        {"actor_url", item.actor_url},
                        {"actor_handle", item.actor_handle},
                        {"kind", item.kind},
                        {"content_html", item.content_html},
                        {"published_at", item.published_at},
                        {"read", item.read},
                        {"media", std::move(media)}};
}

} // namespace

void wire_fediverse_routes(http::router& routes, db::pool& pool, store::store& storage,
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

    // The caller's approved actor, or nullopt — every citizen route starts here.
    auto approved_actor =
        [&pool](const auth::user& user) -> net::awaitable<std::optional<fediverse_actor>> {
        auto identity = co_await fediverse_identity(pool, user);
        if (!identity.has_value() || identity->state != "approved") {
            co_return std::nullopt;
        }
        co_return *identity;
    };

    const auto local_actor_by_username =
        [&pool](std::string_view username) -> net::awaitable<std::optional<fediverse_actor>> {
        auto rows = co_await pool.query(
            std::string{"SELECT "} + kLocalActorColumns +
                " FROM fediverse_actors a "
                "LEFT JOIN users u ON u.id = a.user_id WHERE a.state = 'approved' "
                "AND u.username = $1 AND u.domain = '' AND u.deleted_at IS NULL",
            {std::string{username}});
        if (rows.rows.empty() || !rows.rows[0].cells[0].has_value()) {
            co_return std::nullopt;
        }
        co_return fediverse_actor{.id = *rows.rows[0].cells[0],
                                  .user_id = *rows.rows[0].cells[1],
                                  .username = rows.rows[0].cells[2].value_or(""),
                                  .handle = *rows.rows[0].cells[3],
                                  .state = *rows.rows[0].cells[4],
                                  .note = rows.rows[0].cells[5].value_or(""),
                                  .requested_at = *rows.rows[0].cells[6]};
    };

    const auto content_json = [](http::status code, const std::string& body,
                                 std::string_view type) {
        http::response res{code, 11};
        res.set(http::field::content_type, std::string{type});
        res.body() = body;
        res.prepare_payload();
        return res;
    };

    // ---- signed-in surface -----------------------------------------------------

    // Status is a 200-with-state shape, not 404: "never requested" is the
    // normal first visit of the view, not an error to handle around.
    routes.add(http::verb::get, "/api/v1/fediverse/identity",
               [&pool, cfg, approved_actor](const http::request& req,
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

    routes.add(http::verb::get, "/api/v1/fediverse/follows",
               [&pool, cfg, approved_actor](const http::request& req,
                                            const params&) -> http::net::awaitable<http::response> {
                   const auto user = co_await auth::require_user(pool, req);
                   const auto who = co_await approved_actor(user);
                   if (!who.has_value()) {
                       co_return http::make_problem(http::status::forbidden,
                                                    "Identity is not approved");
                   }
                   const auto follows = co_await list_follows(pool, *who);
                   json::array out;
                   for (const auto& follow : follows) {
                       out.push_back(json::object{{"id", follow.id},
                                                  {"remote_actor", follow.remote_actor},
                                                  {"remote_handle", follow.remote_handle},
                                                  {"state", follow.state},
                                                  {"last_error", follow.last_error}});
                   }
                   co_return http::make_json(http::status::ok, out);
               });

    routes.add(
        http::verb::post, "/api/v1/fediverse/follows",
        [&pool, &storage, cfg, approved_actor, record_audit](
            const http::request& req, const params&) -> http::net::awaitable<http::response> {
            const auto user = co_await auth::require_user(pool, req);
            const auto who = co_await approved_actor(user);
            if (!who.has_value()) {
                co_return http::make_problem(http::status::forbidden, "Identity is not approved");
            }
            const auto body = http::require_object(req);
            const std::string handle = http::require_string(body, "handle");
            const auto row = co_await follow_remote(pool, storage, *who, cfg, handle);
            co_await record_audit(user, "fediverse.follow", handle,
                                  json::object{{"state", row.state}});
            co_return http::make_json(http::status::created,
                                      json::object{{"id", row.id},
                                                   {"remote_actor", row.remote_actor},
                                                   {"remote_handle", row.remote_handle},
                                                   {"state", row.state},
                                                   {"last_error", row.last_error}});
        });

    routes.add(
        http::verb::delete_, "/api/v1/fediverse/follows/{handle}",
        [&pool, cfg, approved_actor, record_audit](
            const http::request& req, const params& p) -> http::net::awaitable<http::response> {
            const auto user = co_await auth::require_user(pool, req);
            const auto who = co_await approved_actor(user);
            if (!who.has_value()) {
                co_return http::make_problem(http::status::forbidden, "Identity is not approved");
            }
            co_await unfollow_remote(pool, *who, cfg, p.at("handle"));
            co_await record_audit(user, "fediverse.unfollow", p.at("handle"), {});
            http::response res{http::status::no_content, 11};
            res.prepare_payload();
            co_return res;
        });

    routes.add(http::verb::get, "/api/v1/fediverse/timeline",
               [&pool, approved_actor](const http::request& req,
                                       const params&) -> http::net::awaitable<http::response> {
                   const auto user = co_await auth::require_user(pool, req);
                   const auto who = co_await approved_actor(user);
                   if (!who.has_value()) {
                       co_return http::make_problem(http::status::forbidden,
                                                    "Identity is not approved");
                   }
                   const std::string before{query_param(req, "before").value_or("")};
                   const auto items = co_await list_fediverse_timeline(pool, user, before);
                   json::array out;
                   for (const auto& item : items) {
                       out.push_back(timeline_item_json(item));
                   }
                   co_return http::make_json(http::status::ok, out);
               });

    routes.add(http::verb::post, "/api/v1/fediverse/timeline/{iid}/read",
               [&pool, approved_actor](const http::request& req,
                                       const params& p) -> http::net::awaitable<http::response> {
                   const auto user = co_await auth::require_user(pool, req);
                   const auto who = co_await approved_actor(user);
                   if (!who.has_value()) {
                       co_return http::make_problem(http::status::forbidden,
                                                    "Identity is not approved");
                   }
                   co_await mark_fediverse_read(pool, user, p.at("iid"));
                   http::response res{http::status::no_content, 11};
                   res.prepare_payload();
                   co_return res;
               });

    routes.add(
        http::verb::post, "/api/v1/fediverse/compose",
        [&pool, &storage, cfg, approved_actor, record_audit](
            const http::request& req, const params&) -> http::net::awaitable<http::response> {
            const auto user = co_await auth::require_user(pool, req);
            const auto who = co_await approved_actor(user);
            if (!who.has_value()) {
                co_return http::make_problem(http::status::forbidden, "Identity is not approved");
            }
            const auto body = http::require_object(req);
            std::string content = http::require_string(body, "content_html");
            if (content.size() > 20000) {
                co_return http::make_problem(http::status::bad_request, "post is too long");
            }
            std::vector<std::string> media_ids;
            if (const auto* media = body.if_contains("media_ids");
                media != nullptr && media->is_array()) {
                for (const auto& id : media->as_array()) {
                    if (id.is_string()) {
                        media_ids.push_back(std::string{id.as_string()});
                    }
                }
            }
            const auto object_uri =
                co_await compose_fediverse_post(pool, storage, *who, cfg, user, content, media_ids);
            co_await record_audit(user, "fediverse.post", object_uri,
                                  json::object{{"media", media_ids.size()}});
            co_return http::make_json(http::status::created,
                                      json::object{{"object_uri", object_uri}});
        });

    // ---- admin approvals ---------------------------------------------------------

    routes.add(http::verb::get, "/api/v1/admin/fediverse/actors",
               [&pool, require_admin](const http::request& req,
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
               [&pool, require_admin, record_audit](const http::request& req, const params& p)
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

    // ---- open-world endpoints (cfg.enabled; signature- or token-gated) ---------
    //
    // These answer strangers on the same listener: discovery, actor documents,
    // the shared inbox and cached-media playback. Never bearer-gated.
    if (cfg.enabled) {
        static http::rate_limiter inbound; // process-wide, one bucket per source

        const auto content_json = [](http::status code, const std::string& body,
                                     std::string_view type) {
            http::response res{code, 11};
            res.set(http::field::content_type, std::string{type});
            res.body() = body;
            res.prepare_payload();
            return res;
        };

        routes.add(
            http::verb::get, "/.well-known/webfinger",
            [&pool, cfg, content_json, local_actor_by_username](
                const http::request& req, const params&) -> http::net::awaitable<http::response> {
                const std::string source{req.find("X-Ether-Remote-Addr") == req.end()
                                             ? ""
                                             : std::string{req["X-Ether-Remote-Addr"].data(),
                                                           req["X-Ether-Remote-Addr"].size()}};
                if (!inbound.allow("webfinger:" + source, 30, std::chrono::seconds{60})) {
                    co_return http::make_problem(http::status::too_many_requests,
                                                 "Too Many Requests");
                }
                constexpr std::string_view prefix = "acct:";
                const std::string resource = query_param(req, "resource").value_or("");
                // resource = acct:user@domain — only OUR domain answers.
                std::string handle{resource.starts_with(prefix) ? resource.substr(prefix.size())
                                                                : resource};
                if (const auto at = handle.find('@'); at != std::string::npos) {
                    if (handle.substr(at + 1) != cfg.domain) {
                        co_return http::make_problem(http::status::not_found, "Not Found");
                    }
                    handle.resize(at);
                } else {
                    co_return http::make_problem(http::status::bad_request,
                                                 "resource must be acct:user@domain");
                }
                const auto actor = co_await local_actor_by_username(handle);
                if (!actor.has_value()) {
                    co_return http::make_problem(http::status::not_found, "Not Found");
                }
                const std::string actor_url = actor_url_for(cfg, handle);
                const std::string body = json::serialize(json::object{
                    {"subject", "acct:" + handle + "@" + cfg.domain},
                    {"links", json::array{json::object{{"rel", "self"},
                                                       {"type", "application/activity+json"},
                                                       {"href", actor_url}}}}});
                co_return content_json(http::status::ok, body, "application/jrd+json");
            });

        routes.add(
            http::verb::get, "/users/{username}",
            [&pool, cfg, content_json, local_actor_by_username](
                const http::request& req, const params& p) -> http::net::awaitable<http::response> {
                if (!valid_handle(p.at("username"))) {
                    co_return http::make_problem(http::status::not_found, "Not Found");
                }
                const auto actor = co_await local_actor_by_username(p.at("username"));
                if (!actor.has_value()) {
                    co_return http::make_problem(http::status::not_found, "Not Found");
                }
                const std::string actor_url = actor_url_for(cfg, actor->username);
                auto key_rows = co_await pool.query(
                    "SELECT public_key_pem FROM fediverse_actors WHERE id = $1::uuid", {actor->id});
                const std::string pem =
                    key_rows.rows.empty() ? "" : key_rows.rows[0].cells[0].value_or("");
                const std::string body = json::serialize(
                    json::object{{"@context", json::array{"https://www.w3.org/ns/activitystreams",
                                                          "https://w3id.org/security/v1"}},
                                 {"id", actor_url},
                                 {"type", "Person"},
                                 {"preferredUsername", actor->username},
                                 {"url", actor_url},
                                 {"inbox", "https://" + cfg.domain + "/fediverse/inbox"},
                                 {"outbox", actor_url + "/outbox"},
                                 {"followers", followers_url_for(cfg, actor->username)},
                                 {"publicKey", json::object{{"id", actor_url + "#main-key"},
                                                            {"owner", actor_url},
                                                            {"publicKeyPem", pem}}}});
                co_return content_json(http::status::ok, body, "application/activity+json");
            });

        routes.add(
            http::verb::get, "/users/{username}/followers",
            [&pool, cfg, content_json, local_actor_by_username](
                const http::request& req, const params& p) -> http::net::awaitable<http::response> {
                if (!valid_handle(p.at("username"))) {
                    co_return http::make_problem(http::status::not_found, "Not Found");
                }
                const auto actor = co_await local_actor_by_username(p.at("username"));
                if (!actor.has_value()) {
                    co_return http::make_problem(http::status::not_found, "Not Found");
                }
                auto rows = co_await pool.query(
                    "SELECT remote_actor FROM fediverse_followers WHERE actor_id = "
                    "$1::uuid ORDER BY created_at LIMIT 200",
                    {actor->id});
                json::array items;
                for (const auto& row : rows.rows) {
                    items.push_back(json::value{row.cells[0].value_or("")});
                }
                const std::string body = json::serialize(
                    json::object{{"@context", "https://www.w3.org/ns/activitystreams"},
                                 {"id", followers_url_for(cfg, actor->username)},
                                 {"type", "OrderedCollection"},
                                 {"totalItems", rows.rows.size()},
                                 {"orderedItems", items}});
                co_return content_json(http::status::ok, body, "application/activity+json");
            });

        routes.add(
            http::verb::get, "/users/{username}/outbox",
            [&pool, cfg, content_json, local_actor_by_username](
                const http::request& req, const params& p) -> http::net::awaitable<http::response> {
                if (!valid_handle(p.at("username"))) {
                    co_return http::make_problem(http::status::not_found, "Not Found");
                }
                const auto actor = co_await local_actor_by_username(p.at("username"));
                if (!actor.has_value()) {
                    co_return http::make_problem(http::status::not_found, "Not Found");
                }
                auto rows = co_await pool.query(
                    "SELECT object_uri, content_html, "
                    "to_char(created_at AT TIME ZONE 'utc', "
                    "'YYYY-MM-DD\"T\"HH24:MI:SS\"Z\"') AS published FROM fediverse_posts "
                    "WHERE actor_id = $1::uuid AND deleted_at IS NULL "
                    "ORDER BY created_at DESC LIMIT 50",
                    {actor->id});
                json::array items;
                for (const auto& row : rows.rows) {
                    items.push_back(json::object{
                        {"id", row.cells[0].value_or("")},
                        {"type", "Create"},
                        {"actor", actor_url_for(cfg, actor->username)},
                        {"published", row.cells[2].value_or("")},
                        {"object",
                         json::object{{"id", row.cells[0].value_or("")},
                                      {"type", "Note"},
                                      {"attributedTo", actor_url_for(cfg, actor->username)},
                                      {"content", row.cells[1].value_or("")},
                                      {"published", row.cells[2].value_or("")}}}});
                }
                const std::string body = json::serialize(
                    json::object{{"@context", "https://www.w3.org/ns/activitystreams"},
                                 {"id", actor_url_for(cfg, actor->username) + "/outbox"},
                                 {"type", "OrderedCollection"},
                                 {"totalItems", rows.rows.size()},
                                 {"orderedItems", items}});
                co_return content_json(http::status::ok, body, "application/activity+json");
            });

        // Shared inbox: verifies the sender's HTTP Signature, then processes
        // the activity for every approved local actor it addresses.
        routes.add(
            http::verb::post, "/fediverse/inbox",
            [&pool, &storage, cfg, local_actor_by_username](
                const http::request& req, const params&) -> http::net::awaitable<http::response> {
                const std::string source{req.find("X-Ether-Remote-Addr") == req.end()
                                             ? ""
                                             : std::string{req["X-Ether-Remote-Addr"].data(),
                                                           req["X-Ether-Remote-Addr"].size()}};
                if (!inbound.allow("inbox:" + source, 120, std::chrono::seconds{60})) {
                    co_return http::make_problem(http::status::too_many_requests,
                                                 "Too Many Requests");
                }
                const std::map<std::string, std::string> headers{
                    {"date",
                     std::string{req[http::field::date].data(), req[http::field::date].size()}},
                    {"digest", std::string{req["Digest"].data(), req["Digest"].size()}},
                    {"signature", std::string{req["Signature"].data(), req["Signature"].size()}}};
                const std::string host{req[http::field::host].data(),
                                       req[http::field::host].size()};
                const std::string body{req.body()};

                // Recipients: /users/<handle> URIs anywhere in the
                // activity (to, cc, object, tag — walk it all).
                const auto parsed = json::parse(body);
                if (!parsed.is_object()) {
                    co_return http::make_problem(http::status::bad_request,
                                                 "activity is not a JSON object");
                }
                const auto& activity = parsed.as_object();
                std::set<std::string> usernames;
                const auto harvest = [&](const auto& self, const json::value& v) -> void {
                    if (v.is_string()) {
                        const std::string text = json_string_of(v);
                        if (const auto marker = text.find("/users/"); marker != std::string::npos) {
                            std::string_view rest{std::string_view{text}.substr(marker + 7)};
                            if (const auto slash = rest.find('/');
                                slash != std::string_view::npos) {
                                rest = rest.substr(0, slash);
                            }
                            if (valid_handle(rest)) {
                                usernames.insert(std::string{rest});
                            }
                        }
                    } else if (v.is_array()) {
                        for (const auto& item : v.as_array()) {
                            self(self, item);
                        }
                    } else if (v.is_object()) {
                        for (const auto& entry : v.as_object()) {
                            self(self, entry.value());
                        }
                    }
                };
                harvest(harvest, json::value{activity});
                if (usernames.empty()) {
                    co_return http::make_problem(http::status::bad_request,
                                                 "activity addresses no local actor");
                }
                for (const auto& username : usernames) {
                    const auto actor = co_await local_actor_by_username(username);
                    if (!actor.has_value()) {
                        continue;
                    }
                    co_await process_inbox_activity(pool, storage, *actor, cfg, body, headers,
                                                    std::string{req.target()}, host, source);
                }
                http::response accepted{http::status::accepted, 11};
                accepted.prepare_payload();
                co_return accepted;
            });

        // Cached media playback: the token is an expiring HMAC capability
        // minted per timeline listing — never a session, never the remote
        // origin (the fingerprint rule: the client never learns it).
        routes.add(http::verb::get, "/media/{token}",
                   [&pool, &storage](const http::request& req,
                                     const params& p) -> http::net::awaitable<http::response> {
                       const auto secret = co_await ensure_media_secret(pool);
                       const auto media_id = verify_media_token(secret, p.at("token"));
                       if (!media_id.has_value()) {
                           co_return http::make_problem(http::status::forbidden,
                                                        "Invalid or expired media link");
                       }
                       auto rows = co_await pool.query(
                           "SELECT hashes::text, mime, size::text FROM fediverse_media "
                           "WHERE id = $1::uuid",
                           {*media_id});
                       if (rows.rows.empty()) {
                           co_return http::make_problem(http::status::not_found,
                                                        "cached media evicted");
                       }
                       const auto hashes = json::parse(rows.rows[0].cells[0].value_or("[]"));
                       if (!hashes.is_array() || hashes.as_array().empty()) {
                           co_return http::make_problem(http::status::not_found, "no cached bytes");
                       }
                       std::vector<std::string> chain;
                       for (const auto& h : hashes.as_array()) {
                           chain.push_back(json_string_of(h));
                       }
                       class media_source final : public http::body_source {
                         public:
                           media_source(store::store& storage, std::vector<std::string> chain)
                               : storage_{storage}, chain_{std::move(chain)} {}
                           net::awaitable<std::optional<std::vector<std::byte>>> next() override {
                               if (at_ >= chain_.size()) {
                                   co_return std::nullopt;
                               }
                               co_return co_await storage_.get(chain_.at(at_++));
                           }

                         private:
                           store::store& storage_;
                           std::vector<std::string> chain_;
                           std::size_t at_{0};
                       };
                       http::response head{http::status::ok, 11};
                       head.set(http::field::content_type,
                                rows.rows[0].cells[1].value_or("application/octet-stream"));
                       head.set(http::field::content_length, rows.rows[0].cells[2].value_or("0"));
                       co_return http::response::streamed(
                           head.plain(), std::make_unique<media_source>(storage, std::move(chain)));
                   });
    }
}

} // namespace ether::sync
