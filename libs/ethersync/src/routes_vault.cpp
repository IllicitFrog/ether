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

void wire_vault_routes(http::router& routes, db::pool& pool, store::store& storage) {
    // ---- password vault (zero-knowledge: blobs only) ----------------------------

    // The master password is seen exactly once, here, to enforce the
    // "not the same as your login password" rule; it is never stored. A
    // captureless lambda (function pointer): capturing lambda coroutines
    // outlive the lambda object they capture through.
    auto (*master_differs)(db::pool&, const auth::user&, const std::string&)
        ->http::net::awaitable<bool> =
        +[](db::pool& db, const auth::user& actor,
            const std::string& master) -> http::net::awaitable<bool> {
        auto rows =
            co_await db.query("SELECT pass_hash FROM users WHERE id = $1::uuid", {actor.id});
        co_return rows.rows.empty() || !auth::verify_password(master, *rows.rows[0].cells[0]);
    };

    routes.add(http::verb::get, "/api/v1/vault",
               [&pool](const request& req, const params&) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   auto rows = co_await pool.query(
                       "SELECT id::text, name, kdf, salt, iterations, check_blob, "
                       "recovery_salt, recovery_blob, "
                       "created_at::text, updated_at::text FROM vaults WHERE user_id = $1::uuid",
                       {actor.id});
                   if (rows.rows.empty()) {
                       co_return http::make_problem(http::status::not_found, "No vault");
                   }
                   const auto& c = rows.rows[0].cells;
                   co_return http::make_json(http::status::ok,
                                             json::object{{"id", *c[0]},
                                                          {"name", *c[1]},
                                                          {"kdf", *c[2]},
                                                          {"salt", *c[3]},
                                                          {"iterations", std::stoll(*c[4])},
                                                          {"check_blob", *c[5]},
                                                          {"recovery_salt", *c[6]},
                                                          {"recovery_blob", *c[7]},
                                                          {"created_at", *c[8]},
                                                          {"updated_at", *c[9]}});
               });

    routes.add(
        http::verb::post, "/api/v1/vault",
        [&pool, master_differs](const request& req,
                                const params&) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            const auto body = http::require_object(req);
            auto existing =
                co_await pool.query("SELECT 1 FROM vaults WHERE user_id = $1::uuid", {actor.id});
            if (!existing.rows.empty()) {
                co_return http::make_problem(http::status::conflict, "Vault exists",
                                             "each account has one vault");
            }
            const auto master = http::require_string(body, "master");
            if (!(co_await master_differs(pool, actor, master))) {
                co_return http::make_problem(
                    http::status::bad_request, "Weak choice",
                    "the vault password must be different from your login password");
            }
            auto inserted = co_await pool.query(
                "INSERT INTO vaults (user_id, name, kdf, salt, iterations, check_blob, "
                "recovery_salt, recovery_blob) "
                "VALUES ($1::uuid, $2, $3, $4, $5, $6, $7, $8) "
                "RETURNING id::text, created_at::text",
                {actor.id,
                 body.if_contains("name") != nullptr && body.at("name").is_string()
                     ? std::string{body.at("name").as_string()}
                     : std::string{"Vault"},
                 body.if_contains("kdf") != nullptr && body.at("kdf").is_string()
                     ? std::string{body.at("kdf").as_string()}
                     : std::string{"pbkdf2-sha256"},
                 http::require_string(body, "salt"),
                 std::to_string(static_cast<long long>(
                     body.if_contains("iterations") != nullptr && body.at("iterations").is_int64()
                         ? std::clamp<std::int64_t>(body.at("iterations").as_int64(), 100000,
                                                    10000000)
                         : 600000)),
                 http::require_string(body, "check_blob"),
                 body.if_contains("recovery_salt") != nullptr &&
                         body.at("recovery_salt").is_string()
                     ? std::string{body.at("recovery_salt").as_string()}
                     : std::string{},
                 body.if_contains("recovery_blob") != nullptr &&
                         body.at("recovery_blob").is_string()
                     ? std::string{body.at("recovery_blob").as_string()}
                     : std::string{}});
            const auto& c = inserted.rows[0].cells;
            co_return http::make_json(http::status::created,
                                      json::object{{"id", *c[0]}, {"created_at", *c[1]}});
        });

    routes.add(http::verb::get, "/api/v1/vault/items",
               [&pool](const request& req, const params&) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   auto rows =
                       co_await pool.query("SELECT i.id::text, i.blob, i.iv, i.updated_at::text "
                                           "FROM vault_items i JOIN vaults v ON v.id = i.vault_id "
                                           "WHERE v.user_id = $1::uuid ORDER BY i.updated_at DESC",
                                           {actor.id});
                   json::array out;
                   for (const auto& row : rows.rows) {
                       out.push_back(json::object{{"id", *row.cells[0]},
                                                  {"blob", *row.cells[1]},
                                                  {"iv", *row.cells[2]},
                                                  {"updated_at", *row.cells[3]}});
                   }
                   co_return http::make_json(http::status::ok, out);
               });

    routes.add(http::verb::post, "/api/v1/vault/items",
               [&pool](const request& req, const params&) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   auto vault = co_await pool.query(
                       "SELECT id::text FROM vaults WHERE user_id = $1::uuid", {actor.id});
                   if (vault.rows.empty()) {
                       co_return http::make_problem(http::status::not_found, "No vault");
                   }
                   auto inserted = co_await pool.query(
                       "INSERT INTO vault_items (vault_id, blob, iv) VALUES ($1::uuid, $2, $3) "
                       "RETURNING id::text, updated_at::text",
                       {*vault.rows[0].cells[0], http::require_string(body, "blob"),
                        http::require_string(body, "iv")});
                   const auto& c = inserted.rows[0].cells;
                   co_return http::make_json(http::status::created,
                                             json::object{{"id", *c[0]}, {"updated_at", *c[1]}});
               });

    routes.add(http::verb::put, "/api/v1/vault/items/{iid}",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   auto rows = co_await pool.query(
                       "UPDATE vault_items i SET blob = $3, iv = $4, updated_at = now() "
                       "FROM vaults v WHERE i.vault_id = v.id AND v.user_id = $1::uuid "
                       "AND i.id = $2::uuid RETURNING i.id::text, i.updated_at::text",
                       {actor.id, p.at("iid"), http::require_string(body, "blob"),
                        http::require_string(body, "iv")});
                   if (rows.rows.empty()) {
                       co_return http::make_problem(http::status::not_found, "Item not found");
                   }
                   const auto& c = rows.rows[0].cells;
                   co_return http::make_json(http::status::ok,
                                             json::object{{"id", *c[0]}, {"updated_at", *c[1]}});
               });

    routes.add(http::verb::delete_, "/api/v1/vault/items/{iid}",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   auto rows = co_await pool.query(
                       "DELETE FROM vault_items i USING vaults v "
                       "WHERE i.vault_id = v.id AND v.user_id = $1::uuid AND i.id = $2::uuid "
                       "RETURNING 1",
                       {actor.id, p.at("iid")});
                   if (rows.rows.empty()) {
                       co_return http::make_problem(http::status::not_found, "Item not found");
                   }
                   response res{http::status::no_content, 11};
                   res.prepare_payload();
                   co_return res;
               });

    // Master-password change: swap KDF params and every item blob in one shot.
    routes.add(http::verb::post, "/api/v1/vault/rekey",
               [&pool, master_differs](const request& req,
                                       const params&) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   const auto master = http::require_string(body, "master");
                   if (!(co_await master_differs(pool, actor, master))) {
                       co_return http::make_problem(
                           http::status::bad_request, "Weak choice",
                           "the vault password must be different from your login password");
                   }
                   const auto* items = body.if_contains("items");
                   if (items == nullptr || !items->is_array() || items->as_array().size() > 10000) {
                       co_return http::make_problem(http::status::bad_request, "Invalid request",
                                                    "items must be an array of re-encrypted "
                                                    "blobs (max 10000)");
                   }
                   co_await pool.with_transaction([&](db::session& tx) -> net::awaitable<void> {
                       // A rekey rotates the key, so the old recovery wrap would
                       // point at a dead key; absent fields clear it.
                       auto vault = co_await tx.query(
                           "UPDATE vaults SET kdf = $2, salt = $3, iterations = $4, "
                           "check_blob = $5, recovery_salt = $6, recovery_blob = $7, "
                           "updated_at = now() WHERE user_id = $1::uuid "
                           "RETURNING id::text",
                           {actor.id,
                            body.if_contains("kdf") != nullptr && body.at("kdf").is_string()
                                ? std::string{body.at("kdf").as_string()}
                                : std::string{"pbkdf2-sha256"},
                            http::require_string(body, "salt"),
                            std::to_string(static_cast<long long>(
                                body.if_contains("iterations") != nullptr &&
                                        body.at("iterations").is_int64()
                                    ? std::clamp<std::int64_t>(body.at("iterations").as_int64(),
                                                               100000, 10000000)
                                    : 600000)),
                            http::require_string(body, "check_blob"),
                            body.if_contains("recovery_salt") != nullptr &&
                                    body.at("recovery_salt").is_string()
                                ? std::string{body.at("recovery_salt").as_string()}
                                : std::string{},
                            body.if_contains("recovery_blob") != nullptr &&
                                    body.at("recovery_blob").is_string()
                                ? std::string{body.at("recovery_blob").as_string()}
                                : std::string{}});
                       if (vault.rows.empty()) {
                           throw http::http_error{http::status::not_found, "No vault"};
                       }
                       const std::string vault_id = *vault.rows[0].cells[0];
                       for (const auto& item : items->as_array()) {
                           if (!item.is_object()) {
                               throw http::http_error{http::status::bad_request, "Invalid item"};
                           }
                           const auto& obj = item.as_object();
                           const std::vector<std::optional<std::string>> item_params{
                               std::string{obj.at("id").as_string()}, vault_id,
                               std::string{obj.at("blob").as_string()},
                               std::string{obj.at("iv").as_string()}};
                           co_await tx.query(
                               "UPDATE vault_items SET blob = $3, iv = $4, updated_at = now() "
                               "WHERE id = $1::uuid AND vault_id = $2::uuid",
                               item_params);
                       }
                       co_return;
                   });
                   co_return http::make_json(http::status::ok, json::object{{"ok", true}});
               });

    routes.add(http::verb::delete_, "/api/v1/vault",
               [&pool](const request& req, const params&) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   auto rows = co_await pool.query(
                       "DELETE FROM vaults WHERE user_id = $1::uuid RETURNING 1", {actor.id});
                   if (rows.rows.empty()) {
                       co_return http::make_problem(http::status::not_found, "No vault");
                   }
                   response res{http::status::no_content, 11};
                   res.prepare_payload();
                   co_return res;
               });

    routes.add(http::verb::get, "/api/v1/blocks",
               [&pool](const request& req, const params&) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   json::array out;
                   for (const auto& block : co_await list_blocks(pool, actor)) {
                       out.push_back(json::object{{"user_id", block.user_id},
                                                  {"username", block.username},
                                                  {"created_at", block.created_at}});
                   }
                   co_return http::make_json(http::status::ok, out);
               });

    routes.add(http::verb::post, "/api/v1/blocks",
               [&pool](const request& req, const params&) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   const auto entry =
                       co_await block_user(pool, actor, http::require_string(body, "username"));
                   co_return http::make_json(http::status::created,
                                             json::object{{"user_id", entry.user_id},
                                                          {"username", entry.username},
                                                          {"created_at", entry.created_at}});
               });

    routes.add(http::verb::delete_, "/api/v1/blocks/{uid}",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   co_await unblock_user(pool, actor, p.at("uid"));
                   response res{http::status::no_content, 11};
                   res.prepare_payload();
                   co_return res;
               });

    routes.add(http::verb::delete_, "/api/v1/spaces/{sid}/recipe-books/{bid}",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   co_await delete_recipe_book(pool, actor, p.at("sid"), p.at("bid"));
                   response res{http::status::no_content, 11};
                   res.prepare_payload();
                   co_return res;
               });

    routes.add(
        http::verb::get, "/api/v1/nodes/{nid}/photo-meta",
        [&pool, &storage](const request& req, const params& p) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            const auto node = co_await get_node(pool, actor, p.at("nid")); // access check
            auto meta = co_await read_photo_meta(pool, node.id);
            if (!meta.has_value() && !node.is_dir) {
                // Photos uploaded before commit-time indexing existed (or whose
                // extraction failed) are backfilled on first view.
                const auto content = co_await node_content(pool, storage, actor, node.id);
                const auto extracted = image::extract_meta(content);
                if (extracted.has_value()) {
                    co_await upsert_photo_meta(pool, node.id, node.space_id, *extracted);
                    meta = std::optional<stored_photo_meta>{{.taken_at = extracted->taken_at,
                                                             .lat = extracted->lat,
                                                             .lon = extracted->lon,
                                                             .make = extracted->make,
                                                             .model = extracted->model,
                                                             .width = extracted->width,
                                                             .height = extracted->height}};
                }
            }
            if (!meta.has_value()) {
                co_return http::make_problem(http::status::not_found, "No photo metadata");
            }
            json::object out{{"taken_at", meta->taken_at}, {"make", meta->make},
                             {"model", meta->model},       {"width", meta->width},
                             {"height", meta->height},     {"node_id", node.id}};
            out["lat"] = meta->lat.has_value() ? json::value{*meta->lat} : json::value{};
            out["lon"] = meta->lon.has_value() ? json::value{*meta->lon} : json::value{};
            co_return http::make_json(http::status::ok, out);
        });

    routes.add(
        http::verb::get, "/api/v1/nodes/{nid}/thumb",
        [&pool, &storage](const request& req, const params& p) -> http::net::awaitable<response> {
            // <img> tags cannot send headers; accept ?token= like the events socket
            // Media elements cannot send headers: the token rides in the query string.
            std::optional<std::string> bearer = auth::bearer_token(req);
            if (!bearer.has_value()) {
                bearer = query_param(req, "token");
            }
            auto actor = co_await auth::resolve_session(pool, bearer.value_or(""));
            if (!actor.has_value()) {
                co_return http::make_problem(http::status::unauthorized, "Missing bearer token");
            }
            std::int64_t size_raw = query_int(req, "size", 256);
            const int size = size_raw == 1024 ? 1024 : 256;
            const node_info node = co_await get_node(pool, *actor, p.at("nid"));
            if (node.is_dir || !node.current_version_id.has_value()) {
                co_return http::make_problem(http::status::not_found, "No thumbnail");
            }
            const std::string version_id = *node.current_version_id;
            if (auto cached = co_await cached_thumbnail(pool, version_id, size);
                cached.has_value()) {
                response res{http::status::ok, 11};
                res.set(http::field::content_type, "image/jpeg");
                res.set(http::field::cache_control, "private, max-age=86400");
                res.body().assign(reinterpret_cast<const char*>(cached->data()), cached->size());
                res.prepare_payload();
                co_return res;
            }
            const auto content = co_await node_content(pool, storage, *actor, node.id);
            const auto thumb = image::make_thumbnail(content, size);
            if (!thumb.has_value()) {
                co_return http::make_problem(http::status::not_found, "Not an image");
            }
            co_await store_thumbnail(pool, version_id, size, *thumb);
            response res{http::status::ok, 11};
            res.set(http::field::content_type, "image/jpeg");
            res.set(http::field::cache_control, "private, max-age=86400");
            res.body().assign(reinterpret_cast<const char*>(thumb->data()), thumb->size());
            res.prepare_payload();
            co_return res;
        });

    routes.add(
        http::verb::get, "/api/v1/chunks/{hash}",
        [&pool, &storage](const request& req, const params& p) -> http::net::awaitable<response> {
            co_await auth::require_user(pool, req);
            const auto chunk = co_await storage.get(p.at("hash"));
            response res{http::status::ok, 11};
            res.set(http::field::content_type, "application/octet-stream");
            res.body().assign(reinterpret_cast<const char*>(chunk.data()), chunk.size());
            res.prepare_payload();
            co_return res;
        });

} // wire_vault_routes

} // namespace ether::sync
