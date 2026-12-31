#include "routes_detail.hpp"

#include <algorithm>
#include <boost/json.hpp>
#include <boost/url.hpp>
#include <chrono>
#include <optional>
#include <string>

#include <spdlog/spdlog.h>

#include <ether/api/api.hpp>
#include <ether/auth/http.hpp>
#include <ether/auth/password.hpp>
#include <ether/auth/sessions.hpp>
#include <ether/content/hash.hpp>
#include <ether/http/json.hpp>
#include <ether/http/problem.hpp>
#include <ether/image/image.hpp>
#include <ether/sync/repo.hpp>
#include <ether/sync/scraper.hpp>

namespace ether::sync {

void wire_admin_routes(http::router& routes, db::pool& pool, store::store& storage) {
    // ---- admin & ops endpoints (require role == "admin") ----------------------

    auto require_admin = [&pool](const request& req) -> http::net::awaitable<auth::user> {
        const auto actor = co_await auth::require_user(pool, req);
        if (actor.role != "admin") {
            throw http::http_error{http::status::forbidden, "Forbidden", "admin role required"};
        }
        co_return actor;
    };

    auto record_audit = [&pool](const auth::user& actor, std::string action, std::string target,
                                const json::object& detail = {}) -> http::net::awaitable<void> {
        co_await pool.query("INSERT INTO audit_log (actor_id, actor, action, target, detail) "
                            "VALUES ($1::uuid, $2, $3, $4, $5::jsonb)",
                            {actor.id, actor.username, std::move(action), std::move(target),
                             json::serialize(detail)});
        co_return;
    };

    routes.add(http::verb::get, "/api/v1/admin/stats",
               [&pool, require_admin](const request& req,
                                      const params&) -> http::net::awaitable<response> {
                   (void)co_await require_admin(req);
                   auto row = co_await pool.query(
                       "SELECT (SELECT count(*) FROM users WHERE domain = '')::text, "
                       "(SELECT count(*) FROM spaces)::text, "
                       "(SELECT count(*) FROM nodes WHERE deleted_at IS NULL)::text, "
                       "(SELECT count(*) FROM chunks)::text, "
                       "(SELECT COALESCE(sum(stored_size), 0) FROM chunks)::text");
                   const auto& c = row.rows[0].cells;
                   co_return http::make_json(http::status::ok,
                                             json::object{{"users", std::stoll(*c[0])},
                                                          {"spaces", std::stoll(*c[1])},
                                                          {"nodes", std::stoll(*c[2])},
                                                          {"chunks", std::stoll(*c[3])},
                                                          {"storage_bytes", std::stoll(*c[4])}});
               });

    // Directory of active LOCAL accounts (for pickers). Federated friends never appear —
    // a shadow is visible only to whoever befriended it; pickers need id and name, not email.
    routes.add(
        http::verb::get, "/api/v1/users",
        [&pool](const request& req, const params&) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            auto rows =
                co_await pool.query("SELECT id::text, username::text, email::text FROM users "
                                    "WHERE domain = '' AND NOT disabled AND approved "
                                    "AND deleted_at IS NULL AND id <> $1::uuid ORDER BY username",
                                    std::vector<std::optional<std::string>>{actor.id});
            json::array out;
            const bool show_email = actor.role == "admin";
            for (const auto& r : rows.rows) {
                out.push_back(json::object{{"id", *r.cells[0]},
                                           {"username", *r.cells[1]},
                                           {"email", show_email ? r.cells[2].value_or("") : ""}});
            }
            co_return http::make_json(http::status::ok, out);
        });

    routes.add(
        http::verb::get, "/api/v1/admin/users",
        [&pool, require_admin](const request& req,
                               const params&) -> http::net::awaitable<response> {
            (void)co_await require_admin(req);
            const int grace = (co_await read_settings(pool)).user_grace_days;
            auto rows = co_await pool.query(
                "SELECT u.id::text, u.username::text, u.email::text, u.role::text, "
                "u.disabled::int::text, "
                "u.quota_bytes::text, u.used_bytes::text, u.created_at::text, "
                "u.approved::int::text, u.deleted_at::text, "
                "EXISTS (SELECT 1 FROM vaults v WHERE v.user_id = u.id)::int::text, "
                "CASE WHEN u.deleted_at IS NULL THEN NULL ELSE "
                "GREATEST(0, CEIL(EXTRACT(EPOCH FROM "
                "(u.deleted_at + ($1::int * interval '1 day') - now())) / 86400))::int::text END, "
                "u.must_change_password::int::text, " +
                    presence_sql("u.id") +
                    " FROM users u WHERE u.domain = '' "
                    "ORDER BY u.approved ASC, u.deleted_at NULLS FIRST, u.created_at",
                {std::to_string(grace)});
            json::array out;
            for (const auto& r : rows.rows) {
                json::object item{{"id", *r.cells[0]},
                                  {"username", *r.cells[1]},
                                  {"email", r.cells[2].value_or("")},
                                  {"role", *r.cells[3]},
                                  {"disabled", *r.cells[4] == "1"},
                                  {"quota_bytes", std::stoll(*r.cells[5])},
                                  {"used_bytes", std::stoll(*r.cells[6])},
                                  {"created_at", *r.cells[7]},
                                  {"approved", *r.cells[8] == "1"}};
                item["deleted_at"] =
                    r.cells[9].has_value() ? json::value{*r.cells[9]} : json::value{};
                item["has_vault"] = *r.cells[10] == "1";
                item["days_left"] =
                    r.cells[11].has_value() ? json::value{std::stoi(*r.cells[11])} : json::value{};
                item["must_change_password"] = *r.cells[12] == "1";
                item["presence"] = r.cells[13].value_or("");
                out.push_back(std::move(item));
            }
            co_return http::make_json(http::status::ok, out);
        });

    routes.add(
        http::verb::post, "/api/v1/admin/users",
        [&pool, require_admin, record_audit](const request& req,
                                             const params&) -> http::net::awaitable<response> {
            const auto actor = co_await require_admin(req);
            const auto body = http::require_object(req);
            const auto username = http::require_string(body, "username");
            // Same rules as self-registration so admin-created accounts can
            // log in through the ordinary username path.
            const bool name_ok =
                username.size() >= 3 && username.size() <= 32 &&
                username.find_first_not_of(
                    "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-") ==
                    std::string::npos;
            if (!name_ok) {
                co_return http::make_problem(
                    http::status::bad_request, "Invalid username",
                    "3..32 characters; letters, digits, dots, underscores, dashes");
            }
            std::optional<std::string> email;
            if (const auto* value = body.if_contains("email");
                value != nullptr && value->is_string() && !value->get_string().empty()) {
                email = std::string{value->get_string()};
            }
            const auto password = http::require_string(body, "password");
            // Same policy as self-service passwords; no auth_limits in scope
            // here, so the floor is the config minimum's own floor (8).
            etherd::validate_new_password(password, 8);
            std::string role = "user";
            if (const auto* r = body.if_contains("role"); r != nullptr && r->is_string()) {
                role = std::string{r->as_string()};
            }
            if (role != "user" && role != "admin") {
                co_return http::make_problem(http::status::bad_request, "Invalid role",
                                             "role must be 'user' or 'admin'");
            }
            std::int64_t quota = 10LL * 1024 * 1024 * 1024;
            if (const auto* q = body.if_contains("quota_bytes"); q != nullptr && q->is_int64()) {
                quota = q->as_int64();
            }
            const std::string hash = auth::hash_password(password);
            db::result res;
            try {
                res = co_await pool.query(
                    "INSERT INTO users (username, email, pass_hash, role, quota_bytes) "
                    "VALUES ($1, NULLIF($2, ''), $3, $4, $5) "
                    "RETURNING id::text, username::text, email::text, role::text, "
                    "disabled::int::text, quota_bytes::text, used_bytes::text, created_at::text",
                    {username, email.value_or(""), hash, role, std::to_string(quota)});
            } catch (const db::error& err) {
                if (err.sqlstate() == "23505") {
                    co_return http::make_problem(
                        http::status::conflict,
                        err.what() != nullptr &&
                                std::string_view{err.what()}.find("users_local_email_idx") !=
                                    std::string_view::npos
                            ? "Email already exists"
                            : "Username already exists");
                }
                throw;
            }
            const auto& r = res.rows[0].cells;
            co_await record_audit(actor, "admin.user.create", username,
                                  json::object{{"role", role}, {"quota_bytes", quota}});
            co_return http::make_json(http::status::created,
                                      json::object{{"id", *r[0]},
                                                   {"username", *r[1]},
                                                   {"email", r[2].value_or("")},
                                                   {"role", *r[3]},
                                                   {"disabled", *r[4] == "1"},
                                                   {"quota_bytes", std::stoll(*r[5])},
                                                   {"used_bytes", std::stoll(*r[6])},
                                                   {"created_at", *r[7]}});
        });

    routes.add(
        http::verb::patch, "/api/v1/admin/users/{uid}",
        [&pool, require_admin, record_audit](const request& req,
                                             const params& p) -> http::net::awaitable<response> {
            const auto actor = co_await require_admin(req);
            const std::string uid = p.at("uid");
            const auto body = http::require_object(req);
            auto cur = co_await pool.query(
                "SELECT username::text, role::text, disabled::int::text, quota_bytes::text, "
                "approved::int::text FROM users WHERE id = $1::uuid",
                {uid});
            if (cur.rows.empty()) {
                co_return http::make_problem(http::status::not_found, "User not found");
            }
            std::string role = *cur.rows[0].cells[1];
            bool disabled = *cur.rows[0].cells[2] == "1";
            std::int64_t quota = std::stoll(*cur.rows[0].cells[3]);
            bool approved = *cur.rows[0].cells[4] == "1";
            if (const auto* r = body.if_contains("role"); r != nullptr && r->is_string()) {
                role = std::string{r->as_string()};
                if (role != "user" && role != "admin") {
                    co_return http::make_problem(http::status::bad_request, "Invalid role");
                }
                // The acting admin can never strip their own role — whoever is
                // acting always remains, so one admin is guaranteed to survive.
                if (role != "admin" && uid == actor.id) {
                    co_return http::make_problem(http::status::bad_request,
                                                 "Cannot demote yourself");
                }
            }
            if (const auto* d = body.if_contains("disabled"); d != nullptr && d->is_bool()) {
                disabled = d->as_bool();
                if (disabled && uid == actor.id) {
                    co_return http::make_problem(http::status::bad_request,
                                                 "Cannot disable yourself");
                }
            }
            if (const auto* q = body.if_contains("quota_bytes"); q != nullptr && q->is_int64()) {
                quota = q->as_int64();
            }
            if (const auto* a = body.if_contains("approved"); a != nullptr && a->is_bool()) {
                approved = a->as_bool();
            }
            // Admin-initiated recovery: set a temporary password, revoke
            // every session, and force rotation at next login.
            bool password_reset = false;
            if (const auto* pw = body.if_contains("password"); pw != nullptr) {
                if (!pw->is_string()) {
                    co_return http::make_problem(http::status::bad_request, "Invalid password");
                }
                const std::string next{pw->as_string()};
                if (next.size() < 8 || next.size() > 1024) {
                    co_return http::make_problem(http::status::bad_request, "Invalid password",
                                                 "password must be 8..1024 characters");
                }
                co_await auth::replace_password(
                    pool, uid, auth::hash_password(next, auth::password_params{}), "");
                co_await pool.query(
                    "UPDATE users SET must_change_password = true WHERE id = $1::uuid", {uid});
                password_reset = true;
            }
            auto updated = co_await pool.query(
                "UPDATE users SET role = $2, disabled = $3, quota_bytes = $4, approved = $5 "
                "WHERE id = $1::uuid "
                "RETURNING id::text, username::text, email::text, role::text, "
                "disabled::int::text, quota_bytes::text, used_bytes::text, created_at::text, "
                "approved::int::text",
                {uid, role, disabled ? "true" : "false", std::to_string(quota),
                 approved ? "true" : "false"});
            const auto& r = updated.rows[0].cells;
            co_await record_audit(
                actor, password_reset ? "admin.user.reset_password" : "admin.user.update", *r[1],
                json::object{{"role", role},
                             {"disabled", disabled},
                             {"quota_bytes", quota},
                             {"approved", approved},
                             {"password_reset", password_reset}});
            co_return http::make_json(http::status::ok,
                                      json::object{{"id", *r[0]},
                                                   {"username", *r[1]},
                                                   {"email", r[2].value_or("")},
                                                   {"role", *r[3]},
                                                   {"disabled", *r[4] == "1"},
                                                   {"quota_bytes", std::stoll(*r[5])},
                                                   {"used_bytes", std::stoll(*r[6])},
                                                   {"created_at", *r[7]},
                                                   {"approved", *r[8] == "1"},
                                                   {"must_change_password", password_reset}});
        });

    routes.add(
        http::verb::delete_, "/api/v1/admin/users/{uid}",
        [&pool, &storage, require_admin,
         record_audit](const request& req, const params& p) -> http::net::awaitable<response> {
            const auto actor = co_await require_admin(req);
            const std::string uid = p.at("uid");
            if (uid == actor.id) {
                co_return http::make_problem(http::status::bad_request, "Cannot delete yourself");
            }
            auto cur = co_await pool.query(
                "SELECT username::text, (deleted_at IS NOT NULL)::int::text, approved::int::text "
                "FROM users WHERE id = $1::uuid",
                {uid});
            if (cur.rows.empty()) {
                co_return http::make_problem(http::status::not_found, "User not found");
            }
            const std::string target_username = *cur.rows[0].cells[0];
            const int grace = (co_await read_settings(pool)).user_grace_days;
            // purge=1 force-deletes, but only a user already inside the grace
            // window — or a pending registration being declined outright (a
            // zero grace setting still wipes plain deletes).
            const bool force = query_param(req, "purge").value_or("0") == "1";
            const bool pending = *cur.rows[0].cells[2] == "0";
            if (force && grace != 0 && *cur.rows[0].cells[1] == "0" && !pending) {
                co_return http::make_problem(http::status::conflict, "User is not deleted yet",
                                             "delete the user first, then force delete");
            }
            const bool immediate = grace == 0 || force;
            co_await pool.query("DELETE FROM sessions WHERE user_id = $1::uuid", {uid});
            if (immediate) {
                co_await pool.query("DELETE FROM users WHERE id = $1::uuid", {uid});
                co_await storage.gc();
            } else {
                co_await pool.query("UPDATE users SET deleted_at = now() WHERE id = $1::uuid AND "
                                    "deleted_at IS NULL",
                                    {uid});
            }
            co_await record_audit(
                actor, "admin.user.delete", target_username,
                json::object{{"grace_days", immediate ? 0 : grace}, {"immediate", immediate}});
            response res{http::status::no_content, 11};
            res.prepare_payload();
            co_return res;
        });

    routes.add(
        http::verb::post, "/api/v1/admin/users/{uid}/restore",
        [&pool, require_admin, record_audit](const request& req,
                                             const params& p) -> http::net::awaitable<response> {
            const auto actor = co_await require_admin(req);
            const std::string uid = p.at("uid");
            auto restored = co_await pool.query(
                "UPDATE users SET deleted_at = NULL WHERE id = $1::uuid AND deleted_at IS NOT NULL "
                "RETURNING username::text",
                {uid});
            if (restored.rows.empty()) {
                co_return http::make_problem(http::status::not_found, "Deleted user not found");
            }
            co_await record_audit(actor, "admin.user.restore", *restored.rows[0].cells[0],
                                  json::object{});
            co_return http::make_json(http::status::ok, json::object{{"ok", true}});
        });

    // Vault reset: the escape hatch for a user who lost both the master
    // password and the recovery code. Entries are unrecoverable by design, so
    // the whole vault (and its items) is deleted; the user starts a new one.
    routes.add(http::verb::delete_, "/api/v1/admin/users/{uid}/vault",
               [&pool, require_admin, record_audit](
                   const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await require_admin(req);
                   const std::string uid = p.at("uid");
                   auto rows = co_await pool.query(
                       "DELETE FROM vaults WHERE user_id = $1::uuid "
                       "RETURNING (SELECT username::text FROM users WHERE id = $1::uuid)",
                       {uid});
                   if (rows.rows.empty()) {
                       co_return http::make_problem(http::status::not_found, "No vault");
                   }
                   co_await record_audit(actor, "admin.user.vault_reset", *rows.rows[0].cells[0],
                                         json::object{});
                   response res{http::status::no_content, 11};
                   res.prepare_payload();
                   co_return res;
               });

    routes.add(http::verb::post, "/api/v1/admin/gc",
               [&pool, &storage, require_admin,
                record_audit](const request& req, const params&) -> http::net::awaitable<response> {
                   const auto actor = co_await require_admin(req);
                   const std::int64_t purged_spaces = co_await purge_expired_spaces(pool);
                   const std::int64_t purged_users = co_await purge_expired_users(pool);
                   const std::int64_t purged_trash = co_await purge_expired_trash(pool);
                   co_await storage.gc();
                   co_await record_audit(actor, "admin.gc", "storage",
                                         json::object{{"spaces_purged", purged_spaces},
                                                      {"users_purged", purged_users},
                                                      {"trash_purged", purged_trash}});
                   co_return http::make_json(http::status::ok,
                                             json::object{{"ok", true},
                                                          {"spaces_purged", purged_spaces},
                                                          {"users_purged", purged_users},
                                                          {"trash_purged", purged_trash}});
               });

    auto settings_json = [](const instance_settings& s) {
        return json::object{
            {"space_grace_days", s.space_grace_days},   {"user_grace_days", s.user_grace_days},
            {"trash_grace_days", s.trash_grace_days},   {"registration_mode", s.registration_mode},
            {"feed_poll_minutes", s.feed_poll_minutes}, {"mb_contact", s.mb_contact},
            {"session_ttl_days", s.session_ttl_days},   {"session_sliding", s.session_sliding}};
    };

    routes.add(http::verb::get, "/api/v1/admin/settings",
               [&pool, require_admin, settings_json](
                   const request& req, const params&) -> http::net::awaitable<response> {
                   (void)co_await require_admin(req);
                   co_return http::make_json(http::status::ok,
                                             settings_json(co_await read_settings(pool)));
               });

    routes.add(
        http::verb::patch, "/api/v1/admin/settings",
        [&pool, require_admin, record_audit,
         settings_json](const request& req, const params&) -> http::net::awaitable<response> {
            const auto actor = co_await require_admin(req);
            const auto body = http::require_object(req);
            // Any recognized field keeps the request valid even when it
            // carries today's value; only actual diffs write and hit the
            // audit log — a resave must not flood the log with no-ops.
            const auto current = co_await read_settings(pool);
            bool changed = false;
            if (const auto* days = body.if_contains("space_grace_days"); days != nullptr) {
                if (!days->is_int64() || days->as_int64() < 0 || days->as_int64() > 3650) {
                    co_return http::make_problem(http::status::bad_request, "Invalid setting",
                                                 "space_grace_days must be 0..3650");
                }
                if (days->as_int64() != current.space_grace_days) {
                    co_await write_space_grace_days(pool, static_cast<int>(days->as_int64()));
                    co_await record_audit(actor, "admin.settings.update", "space_grace_days",
                                          json::object{{"value", days->as_int64()}});
                }
                changed = true;
            }
            if (const auto* udays = body.if_contains("user_grace_days"); udays != nullptr) {
                if (!udays->is_int64() || udays->as_int64() < 0 || udays->as_int64() > 3650) {
                    co_return http::make_problem(http::status::bad_request, "Invalid setting",
                                                 "user_grace_days must be 0..3650");
                }
                if (udays->as_int64() != current.user_grace_days) {
                    co_await write_user_grace_days(pool, static_cast<int>(udays->as_int64()));
                    co_await record_audit(actor, "admin.settings.update", "user_grace_days",
                                          json::object{{"value", udays->as_int64()}});
                }
                changed = true;
            }
            if (const auto* tdays = body.if_contains("trash_grace_days"); tdays != nullptr) {
                if (!tdays->is_int64() || tdays->as_int64() < 0 || tdays->as_int64() > 3650) {
                    co_return http::make_problem(http::status::bad_request, "Invalid setting",
                                                 "trash_grace_days must be 0..3650");
                }
                if (tdays->as_int64() != current.trash_grace_days) {
                    co_await write_trash_grace_days(pool, static_cast<int>(tdays->as_int64()));
                    co_await record_audit(actor, "admin.settings.update", "trash_grace_days",
                                          json::object{{"value", tdays->as_int64()}});
                }
                changed = true;
            }
            if (const auto* mode = body.if_contains("registration_mode"); mode != nullptr) {
                if (!mode->is_string() ||
                    (mode->as_string() != "public" && mode->as_string() != "approval")) {
                    co_return http::make_problem(
                        http::status::bad_request, "Invalid setting",
                        "registration_mode must be 'public' or 'approval'");
                }
                if (mode->as_string() != current.registration_mode) {
                    co_await write_registration_mode(pool, mode->as_string());
                    co_await record_audit(actor, "admin.settings.update", "registration_mode",
                                          json::object{{"value", mode->as_string()}});
                }
                changed = true;
            }
            if (const auto* contact = body.if_contains("mb_contact"); contact != nullptr) {
                if (!contact->is_string() || contact->as_string().size() > 300) {
                    co_return http::make_problem(http::status::bad_request, "Invalid setting",
                                                 "mb_contact must be a short string");
                }
                if (contact->as_string() != current.mb_contact) {
                    co_await write_mb_contact(pool, contact->as_string());
                    co_await record_audit(actor, "admin.settings.update", "mb_contact",
                                          json::object{{"value", contact->as_string()}});
                }
                changed = true;
            }
            if (const auto* minutes = body.if_contains("feed_poll_minutes"); minutes != nullptr) {
                if (!minutes->is_int64() || minutes->as_int64() < 5 || minutes->as_int64() > 1440) {
                    co_return http::make_problem(http::status::bad_request, "Invalid setting",
                                                 "feed_poll_minutes must be 5..1440");
                }
                if (minutes->as_int64() != current.feed_poll_minutes) {
                    co_await write_feed_poll_minutes(pool, static_cast<int>(minutes->as_int64()));
                    co_await record_audit(actor, "admin.settings.update", "feed_poll_minutes",
                                          json::object{{"value", minutes->as_int64()}});
                }
                changed = true;
            }
            if (const auto* days = body.if_contains("session_ttl_days"); days != nullptr) {
                if (!days->is_int64() || days->as_int64() < 1 || days->as_int64() > 365) {
                    co_return http::make_problem(http::status::bad_request, "Invalid setting",
                                                 "session_ttl_days must be 1..365");
                }
                if (days->as_int64() != current.session_ttl_days) {
                    co_await write_session_ttl_days(pool, static_cast<int>(days->as_int64()));
                    co_await record_audit(actor, "admin.settings.update", "session_ttl_days",
                                          json::object{{"value", days->as_int64()}});
                }
                changed = true;
            }
            if (const auto* sliding = body.if_contains("session_sliding"); sliding != nullptr) {
                if (!sliding->is_bool()) {
                    co_return http::make_problem(http::status::bad_request, "Invalid setting",
                                                 "session_sliding must be a boolean");
                }
                if (sliding->as_bool() != current.session_sliding) {
                    co_await write_session_sliding(pool, sliding->as_bool());
                    co_await record_audit(actor, "admin.settings.update", "session_sliding",
                                          json::object{{"value", sliding->as_bool()}});
                }
                changed = true;
            }
            if (!changed) {
                co_return http::make_problem(http::status::bad_request, "Invalid setting",
                                             "no recognized setting provided");
            }
            co_return http::make_json(http::status::ok,
                                      settings_json(co_await read_settings(pool)));
        });

    routes.add(
        http::verb::get, "/api/v1/admin/audit",
        [&pool, require_admin](const request& req,
                               const params&) -> http::net::awaitable<response> {
            (void)co_await require_admin(req);
            // Paged, newest first: the log is unbounded, so the reply
            // carries the total for the pager. limit survives as an
            // alias for per_page (older callers).
            const auto requested = query_int(req, "per_page", query_int(req, "limit", 25));
            const auto per_page = std::clamp<std::int64_t>(requested, 1, 500);
            const auto page = std::max<std::int64_t>(query_int(req, "page", 1), 1);
            auto total_rows = co_await pool.query("SELECT count(*) FROM audit_log", {});
            const std::int64_t total = std::stoll(*total_rows.rows[0].cells[0]);
            auto rows = co_await pool.query(
                "SELECT id::text, actor, action, target, detail::text, created_at::text "
                // Table-qualified: a bare id would bind to the id::text
                // output alias and sort lexicographically (9 before 28).
                "FROM audit_log ORDER BY audit_log.id DESC LIMIT $1 OFFSET $2",
                {std::to_string(per_page), std::to_string((page - 1) * per_page)});
            json::array out;
            for (const auto& r : rows.rows) {
                out.push_back(json::object{{"id", std::stoll(*r.cells[0])},
                                           {"actor", r.cells[1].value_or("")},
                                           {"action", *r.cells[2]},
                                           {"target", r.cells[3].value_or("")},
                                           {"detail", json::parse(r.cells[4].value_or("{}"))},
                                           {"created_at", *r.cells[5]}});
            }
            co_return http::make_json(http::status::ok,
                                      json::object{{"entries", std::move(out)}, {"total", total}});
        });
} // wire_admin_routes

} // namespace ether::sync
