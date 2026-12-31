#include "routes_detail.hpp"

#include "repo_shared.hpp"

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/json.hpp>
#include <boost/url.hpp>
#include <chrono>
#include <optional>
#include <set>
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

// Whole-file decode ceiling for thumbnails and photo-meta backfill: node
// bytes are assembled in RAM, so anything larger is refused rather than
// loaded (matches the commit-time indexing cap in routes_detail.cpp).
constexpr std::int64_t kMaxThumbSourceBytes = 32 * 1024 * 1024;

// A JSON string field, or a fallback when it is absent or not a string (this
// shape also dodges a gcc -Wdangling-pointer false positive on inline temps).
std::string opt_string(const json::object& body, const char* key, std::string dflt = {}) {
    const auto* value = body.if_contains(key);
    return value != nullptr && value->is_string() ? std::string{value->get_string()} : dflt;
}

} // namespace

void wire_vault_routes(http::router& routes, db::pool& pool, store::store& storage) {
    // ---- password vault (zero-knowledge: blobs only) ----------------------------
    //
    // The vault password never travels: everything stored here is derived
    // or sealed client-side (KDF salt, wrapped check blob, item blobs). The
    // server previously accepted the master password once to enforce
    // "must differ from your login password" — which defeated the
    // zero-knowledge property and is now the client's hint, not a rule.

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
        [&pool](const request& req, const params&) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            const auto body = http::require_object(req);
            auto existing =
                co_await pool.query("SELECT 1 FROM vaults WHERE user_id = $1::uuid", {actor.id});
            if (!existing.rows.empty()) {
                co_return http::make_problem(http::status::conflict, "Vault exists",
                                             "each account has one vault");
            }
            auto inserted = co_await pool.query(
                "INSERT INTO vaults (user_id, name, kdf, salt, iterations, check_blob, "
                "recovery_salt, recovery_blob) "
                "VALUES ($1::uuid, $2, $3, $4, $5, $6, $7, $8) "
                "RETURNING id::text, created_at::text",
                {actor.id, opt_string(body, "name", "Vault"),
                 opt_string(body, "kdf", "pbkdf2-sha256"), http::require_string(body, "salt"),
                 std::to_string(static_cast<long long>(
                     body.if_contains("iterations") != nullptr && body.at("iterations").is_int64()
                         ? std::clamp<std::int64_t>(body.at("iterations").as_int64(), 600000,
                                                    10000000)
                         : 600000)),
                 http::require_string(body, "check_blob"), opt_string(body, "recovery_salt"),
                 opt_string(body, "recovery_blob")});
            const auto& c = inserted.rows[0].cells;
            co_return http::make_json(http::status::created,
                                      json::object{{"id", *c[0]}, {"created_at", *c[1]}});
        });

    routes.add(http::verb::get, "/api/v1/vault/items",
               [&pool](const request& req, const params&) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   auto rows =
                       co_await pool.query("SELECT i.id::text, i.blob, i.iv, i.updated_at::text, "
                                           "i.folder_id::text "
                                           "FROM vault_items i JOIN vaults v ON v.id = i.vault_id "
                                           "WHERE v.user_id = $1::uuid ORDER BY i.updated_at DESC",
                                           {actor.id});
                   json::array out;
                   for (const auto& row : rows.rows) {
                       json::object item{{"id", *row.cells[0]},
                                         {"blob", *row.cells[1]},
                                         {"iv", *row.cells[2]},
                                         {"updated_at", *row.cells[3]}};
                       item["folder_id"] =
                           row.cells[4].has_value() ? json::value{*row.cells[4]} : json::value{};
                       out.push_back(std::move(item));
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
                   std::optional<std::string> folder_id;
                   if (const auto* value = body.if_contains("folder_id");
                       value != nullptr && value->is_string() && !value->get_string().empty()) {
                       folder_id = std::string{value->get_string()};
                       auto folder = co_await pool.query(
                           "SELECT 1 FROM vault_folders f JOIN vaults v ON v.id = f.vault_id "
                           "WHERE f.id = $2::uuid AND v.user_id = $1::uuid",
                           {actor.id, *folder_id});
                       if (folder.rows.empty()) {
                           co_return http::make_problem(http::status::bad_request, "Invalid folder",
                                                        "folder is not in this vault");
                       }
                   }
                   auto inserted = co_await pool.query(
                       "INSERT INTO vault_items (vault_id, blob, iv, folder_id) "
                       "VALUES ($1::uuid, $2, $3, $4::uuid) "
                       "RETURNING id::text, updated_at::text",
                       {*vault.rows[0].cells[0], http::require_string(body, "blob"),
                        http::require_string(body, "iv"), folder_id});
                   const auto& c = inserted.rows[0].cells;
                   co_return http::make_json(http::status::created,
                                             json::object{{"id", *c[0]}, {"updated_at", *c[1]}});
               });

    // ---- folders: sealed names, organized client-side ---------------------------
    routes.add(http::verb::get, "/api/v1/vault/folders",
               [&pool](const request& req, const params&) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   auto rows = co_await pool.query(
                       "SELECT f.id::text, f.name_blob, f.name_iv, f.position::text "
                       "FROM vault_folders f JOIN vaults v ON v.id = f.vault_id "
                       "WHERE v.user_id = $1::uuid ORDER BY f.position, f.created_at",
                       {actor.id});
                   json::array out;
                   for (const auto& row : rows.rows) {
                       out.push_back(json::object{{"id", *row.cells[0]},
                                                  {"name_blob", *row.cells[1]},
                                                  {"name_iv", *row.cells[2]},
                                                  {"position", *row.cells[3]}});
                   }
                   co_return http::make_json(http::status::ok, out);
               });

    routes.add(http::verb::post, "/api/v1/vault/folders",
               [&pool](const request& req, const params&) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   auto vault = co_await pool.query(
                       "SELECT id::text FROM vaults WHERE user_id = $1::uuid", {actor.id});
                   if (vault.rows.empty()) {
                       co_return http::make_problem(http::status::not_found, "No vault");
                   }
                   auto inserted = co_await pool.query(
                       "INSERT INTO vault_folders (vault_id, name_blob, name_iv, position) "
                       "VALUES ($1::uuid, $2, $3, "
                       "        (SELECT COALESCE(MAX(position), 0) + 1 FROM vault_folders "
                       "         WHERE vault_id = $1::uuid)) "
                       "RETURNING id::text, position::text",
                       {*vault.rows[0].cells[0], http::require_string(body, "name_blob"),
                        http::require_string(body, "name_iv")});
                   const auto& c = inserted.rows[0].cells;
                   co_return http::make_json(http::status::created,
                                             json::object{{"id", *c[0]}, {"position", *c[1]}});
               });

    routes.add(http::verb::put, "/api/v1/vault/folders/{fid}",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   auto rows = co_await pool.query(
                       "UPDATE vault_folders f SET name_blob = $3, name_iv = $4 "
                       "FROM vaults v WHERE f.vault_id = v.id AND v.user_id = $1::uuid "
                       "AND f.id = $2::uuid RETURNING f.id::text",
                       {actor.id, p.at("fid"), http::require_string(body, "name_blob"),
                        http::require_string(body, "name_iv")});
                   if (rows.rows.empty()) {
                       co_return http::make_problem(http::status::not_found, "Folder not found");
                   }
                   co_return http::make_json(http::status::ok, json::object{{"ok", true}});
               });

    routes.add(http::verb::delete_, "/api/v1/vault/folders/{fid}",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   // Entries survive: their folder_id is set to NULL (unfiled).
                   auto rows = co_await pool.query(
                       "DELETE FROM vault_folders f USING vaults v "
                       "WHERE f.vault_id = v.id AND v.user_id = $1::uuid AND f.id = $2::uuid "
                       "RETURNING f.id::text",
                       {actor.id, p.at("fid")});
                   if (rows.rows.empty()) {
                       co_return http::make_problem(http::status::not_found, "Folder not found");
                   }
                   response res{http::status::no_content, 11};
                   res.prepare_payload();
                   co_return res;
               });

    routes.add(
        http::verb::put, "/api/v1/vault/items/{iid}",
        [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            const auto body = http::require_object(req);
            // folder_id in the body assigns (uuid) or clears (null); an
            // absent key leaves the entry's folder untouched. A folder
            // from another vault is refused.
            bool set_folder = body.if_contains("folder_id") != nullptr;
            std::optional<std::string> folder_id;
            if (set_folder) {
                const auto& value = body.at("folder_id");
                if (value.is_string() && !value.get_string().empty()) {
                    folder_id = std::string{value.get_string()};
                    auto folder = co_await pool.query(
                        "SELECT 1 FROM vault_folders f JOIN vaults v ON v.id = f.vault_id "
                        "WHERE f.id = $2::uuid AND v.user_id = $1::uuid",
                        {actor.id, *folder_id});
                    if (folder.rows.empty()) {
                        co_return http::make_problem(http::status::bad_request, "Invalid folder",
                                                     "folder is not in this vault");
                    }
                }
            }
            std::string sql = "UPDATE vault_items i SET blob = $3, iv = $4, updated_at = now() ";
            std::vector<std::optional<std::string>> sql_params{actor.id, p.at("iid"),
                                                               http::require_string(body, "blob"),
                                                               http::require_string(body, "iv")};
            if (set_folder) {
                sql += ", folder_id = $5::uuid";
                sql_params.push_back(folder_id);
            }
            sql += " FROM vaults v WHERE i.vault_id = v.id AND v.user_id = $1::uuid "
                   "AND i.id = $2::uuid RETURNING i.id::text, i.updated_at::text";
            auto rows = co_await pool.query(sql, sql_params);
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
    // Folder names are sealed under the same key, so they travel here too
    // (optional `folders` array). A rotation must cover every entry — a
    // straggler stays sealed under the dead key. A request that leaves the key
    // as it is (setting up or rotating a recovery code) re-seals nothing and
    // may post an empty array.
    routes.add(
        http::verb::post, "/api/v1/vault/rekey",
        [&pool](const request& req, const params&) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            const auto body = http::require_object(req);
            const auto* items = body.if_contains("items");
            if (items == nullptr || !items->is_array() || items->as_array().size() > 10000) {
                co_return http::make_problem(http::status::bad_request, "Invalid request",
                                             "items must be an array of re-encrypted "
                                             "blobs (max 10000)");
            }
            const auto* folders = body.if_contains("folders");
            if (folders != nullptr &&
                (!folders->is_array() || folders->as_array().size() > 10000)) {
                co_return http::make_problem(http::status::bad_request, "Invalid request",
                                             "folders must be an array of re-encrypted "
                                             "names (max 10000)");
            }
            const std::string kdf = opt_string(body, "kdf", "pbkdf2-sha256");
            const std::string salt = http::require_string(body, "salt");
            const std::string check_blob = http::require_string(body, "check_blob");
            const std::string iterations = std::to_string(static_cast<long long>(
                body.if_contains("iterations") != nullptr && body.at("iterations").is_int64()
                    ? std::clamp<std::int64_t>(body.at("iterations").as_int64(), 600000, 10000000)
                    : 600000));
            // True when every posted id is a row of THIS vault, posted once,
            // and the table holds no other row. `table` is one of two literals
            // here, never client input.
            const auto covers = [](db::session& tx, std::string_view table,
                                   const std::string& vault_id, const std::set<std::string>& ids,
                                   std::size_t postings) -> net::awaitable<bool> {
                std::string joined;
                for (const auto& id : ids) {
                    if (!joined.empty()) {
                        joined += ',';
                    }
                    joined += id;
                }
                const std::string t{table};
                auto counted =
                    co_await tx.query("SELECT (SELECT count(*) FROM " + t +
                                          " WHERE vault_id = $1::uuid), "
                                          "(SELECT count(*) FROM unnest($2::uuid[]) AS u JOIN " +
                                          t + " r ON r.id = u AND r.vault_id = $1::uuid)",
                                      {vault_id, "{" + joined + "}"});
                const auto& cells = counted.rows.at(0).cells;
                const auto posted = static_cast<std::int64_t>(ids.size());
                const auto held = std::stoll(*cells[0]);  // rows the table has
                const auto mine = std::stoll(*cells[1]);  // posted ids that are its rows
                const bool once = ids.size() == postings; // no id repeated
                co_return held == posted&& mine == posted&& once;
            };
            co_await pool.with_transaction([&](db::session& tx) -> net::awaitable<void> {
                auto current = co_await tx.query(
                    "SELECT id::text, kdf, salt, iterations::text, check_blob FROM vaults "
                    "WHERE user_id = $1::uuid FOR UPDATE",
                    {actor.id});
                if (current.rows.empty()) {
                    throw http::http_error{http::status::not_found, "No vault"};
                }
                const auto& have = current.rows[0].cells;
                const std::string vault_id = *have[0];
                // The same KDF, params and check blob mean the same key.
                const bool same_key = have[1].value_or("") == kdf && have[2].value_or("") == salt &&
                                      have[3].value_or("") == iterations &&
                                      have[4].value_or("") == check_blob;
                // A rekey rotates the key, so the old recovery wrap would
                // point at a dead key; absent fields clear it.
                co_await tx.query("UPDATE vaults SET kdf = $2, salt = $3, iterations = $4, "
                                  "check_blob = $5, recovery_salt = $6, recovery_blob = $7, "
                                  "updated_at = now() WHERE user_id = $1::uuid",
                                  {actor.id, kdf, salt, iterations, check_blob,
                                   opt_string(body, "recovery_salt"),
                                   opt_string(body, "recovery_blob")});
                std::set<std::string> item_ids;
                for (const auto& item : items->as_array()) {
                    if (!item.is_object()) {
                        throw http::http_error{http::status::bad_request, "Invalid item"};
                    }
                    const auto& obj = item.as_object();
                    const std::string id{obj.at("id").as_string()};
                    require_uuid(id);
                    item_ids.insert(id);
                    co_await tx.query(
                        "UPDATE vault_items SET blob = $3, iv = $4, updated_at = now() "
                        "WHERE id = $1::uuid AND vault_id = $2::uuid",
                        {id, vault_id, std::string{obj.at("blob").as_string()},
                         std::string{obj.at("iv").as_string()}});
                }
                if (!same_key && !(co_await covers(tx, "vault_items", vault_id, item_ids,
                                                   items->as_array().size()))) {
                    throw http::http_error{http::status::bad_request, "Invalid request",
                                           "rekey must cover every entry"};
                }
                if (folders != nullptr) {
                    std::set<std::string> folder_ids;
                    for (const auto& folder : folders->as_array()) {
                        if (!folder.is_object()) {
                            throw http::http_error{http::status::bad_request, "Invalid folder"};
                        }
                        const auto& obj = folder.as_object();
                        const std::string id{obj.at("id").as_string()};
                        require_uuid(id);
                        folder_ids.insert(id);
                        co_await tx.query("UPDATE vault_folders SET name_blob = $3, name_iv = $4 "
                                          "WHERE id = $1::uuid AND vault_id = $2::uuid",
                                          {id, vault_id,
                                           std::string{obj.at("name_blob").as_string()},
                                           std::string{obj.at("name_iv").as_string()}});
                    }
                    // Absent array means "no folders to rename"; a present one
                    // must cover every folder, or a sealed name outlives the key.
                    if (!same_key && !(co_await covers(tx, "vault_folders", vault_id, folder_ids,
                                                       folders->as_array().size()))) {
                        throw http::http_error{http::status::bad_request, "Invalid request",
                                               "rekey must cover every folder"};
                    }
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
            if (!meta.has_value() && !node.is_dir && node.size <= kMaxThumbSourceBytes) {
                // Photos uploaded before commit-time indexing existed (or whose
                // extraction failed) are backfilled on first view. Decode is CPU
                // work: hop to the worker pool so the io loop keeps serving.
                const auto extracted = co_await net::co_spawn(
                    pool.worker_executor(),
                    [&]() -> net::awaitable<std::optional<image::photo_meta>> {
                        const auto content = co_await node_content(pool, storage, actor, node.id);
                        co_return image::extract_meta(content);
                    },
                    net::use_awaitable);
                if (extracted.has_value()) {
                    co_await upsert_photo_meta(pool, node.id, node.space_id, *extracted);
                    meta = std::optional<stored_photo_meta>{{.taken_at = extracted->taken_at,
                                                             .lat = extracted->lat,
                                                             .lon = extracted->lon,
                                                             .make = extracted->make,
                                                             .model = extracted->model,
                                                             .width = extracted->width,
                                                             .height = extracted->height,
                                                             .tags = {}}};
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
            // Media elements cannot send headers; the token rides in the query.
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
            if (node.is_dir || !node.current_version_id.has_value() ||
                node.size > kMaxThumbSourceBytes) {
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
            // Decode + JPEG re-encode is CPU work on up to 32 MiB: hop to the
            // worker pool so the io loop keeps serving other connections.
            const auto thumb = co_await net::co_spawn(
                pool.worker_executor(),
                [&]() -> net::awaitable<std::optional<std::vector<std::byte>>> {
                    const auto content = co_await node_content(pool, storage, *actor, node.id);
                    co_return image::make_thumbnail(content, size);
                },
                net::use_awaitable);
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

} // wire_vault_routes

} // namespace ether::sync
