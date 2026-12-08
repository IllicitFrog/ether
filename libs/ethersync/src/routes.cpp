#include "ether/sync/routes.hpp"

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/use_future.hpp>
#include <boost/json.hpp>
#include <boost/url.hpp>
#include <chrono>
#include <optional>
#include <string>

#include <spdlog/spdlog.h>

#include <ether/auth/http.hpp>
#include <ether/content/hash.hpp>
#include <ether/http/json.hpp>
#include <ether/http/problem.hpp>
#include <ether/image/image.hpp>
#include <ether/sync/repo.hpp>

namespace ether::sync {

namespace http = ether::http;
namespace auth = ether::auth;
namespace db = ether::db;
namespace store = ether::store;
namespace json = boost::json;
using request = http::request;
using response = http::response;
using params = std::map<std::string, std::string>;

namespace {

std::optional<std::string> query_param(const request& req, std::string_view key) {
    const auto parsed = boost::urls::parse_origin_form(req.target());
    if (!parsed.has_value()) {
        return std::nullopt;
    }
    for (const auto& param : parsed->params()) {
        if (param.key == key) {
            return std::string{param.value.begin(), param.value.end()};
        }
    }
    return std::nullopt;
}

std::int64_t query_int(const request& req, std::string_view key, std::int64_t fallback) {
    const auto value = query_param(req, key);
    if (!value.has_value()) {
        return fallback;
    }
    try {
        return std::stoll(*value);
    } catch (const std::exception&) {
        throw http::http_error{http::status::bad_request, "Invalid query parameter",
                               std::string{key} + " must be an integer"};
    }
}

json::value space_json(const space_info& space) {
    return json::object{{"id", space.id},     {"name", space.name},
                        {"kind", space.kind}, {"retention_versions", space.retention_versions},
                        {"seq", space.seq},   {"created_at", space.created_at}};
}

json::value node_json(const node_info& node) {
    json::object out{{"id", node.id},     {"space_id", node.space_id},
                     {"name", node.name}, {"is_dir", node.is_dir},
                     {"size", node.size}, {"trashed", node.trashed}};
    out["parent_id"] = node.parent_id.has_value() ? json::value{*node.parent_id} : json::value{};
    out["current_version_id"] =
        node.current_version_id.has_value() ? json::value{*node.current_version_id} : json::value{};
    return out;
}

json::value grant_json(const grant_info& grant) {
    json::object out{{"id", grant.id},
                     {"space_id", grant.space_id},
                     {"principal_type", grant.principal_type},
                     {"principal_id", grant.principal_id},
                     {"principal_name", grant.principal_name},
                     {"role", grant.role},
                     {"created_at", grant.created_at}};
    out["node_id"] = grant.node_id.has_value() ? json::value{*grant.node_id} : json::value{};
    return out;
}

json::value shared_json(const shared_entry& entry) {
    json::object out{{"space_id", entry.space_id},
                     {"space_name", entry.space_name},
                     {"space_kind", entry.space_kind},
                     {"node_name", entry.node_name},
                     {"is_dir", entry.is_dir},
                     {"size", entry.size},
                     {"role", entry.role},
                     {"owner_email", entry.owner_email}};
    out["node_id"] = entry.node_id.has_value() ? json::value{*entry.node_id} : json::value{};
    return out;
}

json::value entry_json(const journal_entry& entry) {
    json::object out{{"seq", entry.seq},   {"node_id", entry.node_id}, {"kind", entry.kind},
                     {"name", entry.name}, {"is_dir", entry.is_dir},   {"size", entry.size},
                     {"ts", entry.ts}};
    out["parent_id"] = entry.parent_id.has_value() ? json::value{*entry.parent_id} : json::value{};
    out["version_id"] =
        entry.version_id.has_value() ? json::value{*entry.version_id} : json::value{};
    return out;
}

std::vector<manifest_chunk> parse_manifest(const json::object& body, std::uint64_t& size) {
    const auto* chunks = body.if_contains("chunks");
    if (chunks == nullptr || !chunks->is_array()) {
        throw http::http_error{http::status::bad_request, "Invalid manifest",
                               "expected a chunks array"};
    }
    if (const auto declared = body.if_contains("size");
        declared == nullptr || !declared->is_int64()) {
        throw http::http_error{http::status::bad_request, "Invalid manifest",
                               "expected an integer size"};
    } else {
        size = static_cast<std::uint64_t>(declared->get_int64());
    }
    std::vector<manifest_chunk> out;
    for (const auto& chunk : chunks->as_array()) {
        if (!chunk.is_object()) {
            throw http::http_error{http::status::bad_request, "Invalid manifest"};
        }
        const auto& obj = chunk.as_object();
        out.push_back(
            manifest_chunk{.hash_hex = http::require_string(obj, "hash"),
                           .size = static_cast<std::uint64_t>(obj.at("size").as_int64()),
                           .offset = static_cast<std::uint64_t>(obj.at("offset").as_int64())});
    }
    return out;
}

} // namespace

namespace {

constexpr std::int64_t kMaxPluginBytes = 32 * 1024 * 1024;

std::string role_name(access_role role) {
    switch (role) {
    case access_role::owner:
        return "owner";
    case access_role::editor:
        return "editor";
    case access_role::viewer:
        return "viewer";
    default:
        return "none";
    }
}

// Runs a db::pool coroutine synchronously on an isolated io_context so plugin
// host callbacks never block the server's io_context.
template <typename T> T sync_db(http::net::awaitable<T> coro) {
    boost::asio::io_context local;
    auto fut = boost::asio::co_spawn(local, std::move(coro), boost::asio::use_future);
    local.run();
    return fut.get();
}

plugin::host_callbacks make_plugin_host(db::pool& pool, const std::string& space_id,
                                        const std::string& user_id) {
    plugin::host_callbacks host;
    host.db_put = [&pool, space_id, user_id](const std::string& record_type,
                                             const json::value& data,
                                             const std::optional<std::string>& id,
                                             const std::optional<std::string>& node_id,
                                             const std::string& sort_key) -> std::string {
        const std::string payload = json::serialize(data);
        if (id.has_value()) {
            auto rows = sync_db(pool.query(
                "UPDATE plugin_records SET data = $1::jsonb, sort_key = $2, updated_at = now() "
                "WHERE id = $3::uuid AND space_id = $4::uuid RETURNING id::text",
                {payload, sort_key, *id, space_id}));
            if (!rows.rows.empty()) {
                return *rows.rows[0].cells[0];
            }
        }
        if (node_id.has_value()) {
            auto rows = sync_db(pool.query(
                "INSERT INTO plugin_records (space_id, node_id, record_type, sort_key, data, "
                "created_by) VALUES ($1::uuid, $2::uuid, $3, $4, $5::jsonb, $6::uuid) "
                "ON CONFLICT (space_id, node_id, record_type) WHERE node_id IS NOT NULL "
                "DO UPDATE SET sort_key = EXCLUDED.sort_key, data = EXCLUDED.data, "
                "updated_at = now() RETURNING id::text",
                {space_id, *node_id, record_type, sort_key, payload, user_id}));
            return rows.rows.empty() ? std::string{} : *rows.rows[0].cells[0];
        }
        auto rows = sync_db(pool.query(
            "INSERT INTO plugin_records (space_id, record_type, sort_key, data, created_by) "
            "VALUES ($1::uuid, $2, $3, $4::jsonb, $5::uuid) RETURNING id::text",
            {space_id, record_type, sort_key, payload, user_id}));
        return rows.rows.empty() ? std::string{} : *rows.rows[0].cells[0];
    };
    host.db_query = [&pool, space_id](const std::string& record_type,
                                      const std::optional<std::string>& node_id, int limit,
                                      int offset) -> json::array {
        db::result rows;
        if (node_id.has_value()) {
            rows = sync_db(pool.query(
                "SELECT id::text, node_id::text, record_type, sort_key, data::text, "
                "created_at::text FROM plugin_records "
                "WHERE space_id = $1::uuid AND record_type = $2 AND node_id = $3::uuid "
                "ORDER BY sort_key DESC, created_at DESC LIMIT $4 OFFSET $5",
                {space_id, record_type, *node_id, std::to_string(limit), std::to_string(offset)}));
        } else {
            rows = sync_db(
                pool.query("SELECT id::text, node_id::text, record_type, sort_key, data::text, "
                           "created_at::text FROM plugin_records "
                           "WHERE space_id = $1::uuid AND record_type = $2 "
                           "ORDER BY sort_key DESC, created_at DESC LIMIT $3 OFFSET $4",
                           {space_id, record_type, std::to_string(limit), std::to_string(offset)}));
        }
        json::array out;
        for (const auto& r : rows.rows) {
            json::object item{
                {"id", *r.cells[0]},
                {"node_id", r.cells[1].has_value() ? json::value{*r.cells[1]} : json::value{}},
                {"record_type", *r.cells[2]},
                {"sort_key", r.cells[3].value_or("")},
                {"data", json::parse(r.cells[4].value_or("{}"))},
                {"created_at", r.cells[5].value_or("")},
            };
            out.push_back(std::move(item));
        }
        return out;
    };
    host.db_delete = [&pool, space_id](const std::string& id) -> bool {
        auto res = sync_db(
            pool.query("DELETE FROM plugin_records WHERE id = $1::uuid AND space_id = $2::uuid",
                       {id, space_id}));
        return res.affected > 0;
    };
    return host;
}

// Dispatches on_commit to the space's plugin (if any). Failures degrade to a
// logged warning so uploads never fail because of a plugin script.
http::net::awaitable<void> run_plugin_on_commit(db::pool& pool, store::store& storage,
                                                plugin::manager* plugins, const auth::user& actor,
                                                const std::string& space_id,
                                                const node_info& node) {
    if (plugins == nullptr || node.is_dir || node.size > kMaxPluginBytes ||
        !node.current_version_id.has_value()) {
        co_return;
    }
    auto row = co_await pool.query("SELECT name, kind FROM spaces WHERE id = $1::uuid", {space_id});
    if (row.rows.empty()) {
        co_return;
    }
    const std::string space_name = *row.rows[0].cells[0];
    const std::string kind = *row.rows[0].cells[1];
    if (kind == "files" || !plugins->knows_kind(kind)) {
        co_return;
    }
    try {
        const auto content = co_await node_content(pool, storage, actor, node.id);
        plugin::call_context ctx{
            .space_id = space_id,
            .space_name = space_name,
            .user_id = actor.id,
            .user_email = actor.email,
            .role = "editor",
            .state = {},
        };
        plugin::commit_event ev{
            .node_id = node.id,
            .version_id = *node.current_version_id,
            .name = node.name,
            .size = node.size,
            .bytes = content,
        };
        const auto host = make_plugin_host(pool, space_id, actor.id);
        plugins->on_commit(kind, ctx, ev, host);
    } catch (const std::exception& err) {
        spdlog::warn("plugin {} on_commit failed for {}: {}", kind, node.name, err.what());
    }
    co_return;
}

} // namespace

void wire_sync_routes(http::router& routes, db::pool& pool, store::store& storage,
                      plugin::manager* plugins) {
    routes.add(
        http::verb::post, "/api/v1/spaces",
        [&pool, plugins](const request& req, const params&) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            const auto body = http::require_object(req);
            const auto name = http::require_string(body, "name");
            std::string kind = "files";
            if (const auto* value = body.if_contains("kind");
                value != nullptr && value->is_string()) {
                kind = std::string{value->get_string()};
            }
            if (plugins != nullptr && !plugins->knows_kind(kind)) {
                co_return http::make_problem(http::status::bad_request, "Unknown space kind",
                                             "no installed plugin provides kind '" + kind + "'");
            }
            co_return http::make_json(http::status::created,
                                      space_json(co_await create_space(pool, actor, name, kind)));
        });

    routes.add(http::verb::get, "/api/v1/spaces",
               [&pool](const request& req, const params&) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   json::array spaces;
                   for (const auto& space : co_await list_spaces(pool, actor)) {
                       spaces.push_back(space_json(space));
                   }
                   co_return http::make_json(http::status::ok, spaces);
               });

    routes.add(http::verb::get, "/api/v1/spaces/{sid}",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   co_return http::make_json(
                       http::status::ok, space_json(co_await get_space(pool, actor, p.at("sid"))));
               });

    routes.add(
        http::verb::post, "/api/v1/spaces/{sid}/nodes",
        [&pool, &storage, plugins](const request& req,
                                   const params& p) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            const auto body = http::require_object(req);
            const auto name = http::require_string(body, "name");
            const auto kind = http::require_string(body, "kind");
            std::optional<std::string> parent;
            if (const auto* value = body.if_contains("parent_id");
                value != nullptr && value->is_string()) {
                parent = std::string{value->get_string()};
            }
            if (kind == "dir") {
                co_return http::make_json(
                    http::status::created,
                    node_json(co_await mkdir(pool, actor, p.at("sid"), parent, name)));
            }
            if (kind != "file") {
                throw http::http_error{http::status::bad_request, "Invalid kind",
                                       "kind must be 'dir' or 'file'"};
            }
            std::uint64_t size = 0;
            commit_request commit_req;
            commit_req.parent_id = parent;
            commit_req.name = name;
            commit_req.chunks = parse_manifest(body, size);
            commit_req.size = size;
            const auto result = co_await commit(pool, storage, actor, p.at("sid"), commit_req);
            co_await run_plugin_on_commit(pool, storage, plugins, actor, p.at("sid"), result.node);
            co_return http::make_json(http::status::created,
                                      json::object{{"node", node_json(result.node)},
                                                   {"version_id", result.version_id},
                                                   {"conflict_copied", result.conflict_copied}});
        });

    routes.add(http::verb::get, "/api/v1/spaces/{sid}/nodes",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   std::optional<std::string> parent;
                   if (const auto value = query_param(req, "parent_id")) {
                       if (*value != "root") {
                           parent = *value;
                       }
                   }
                   const bool trashed = query_param(req, "trashed").value_or("0") == "1";
                   json::array children;
                   for (const auto& node :
                        co_await list_children(pool, actor, p.at("sid"), parent, trashed)) {
                       children.push_back(node_json(node));
                   }
                   co_return http::make_json(http::status::ok, children);
               });

    routes.add(http::verb::get, "/api/v1/spaces/{sid}/changes",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto cursor = query_int(req, "cursor", 0);
                   const auto limit = std::min<std::int64_t>(query_int(req, "limit", 1000), 10000);
                   json::array entries;
                   for (const auto& entry :
                        co_await pull_changes(pool, actor, p.at("sid"), cursor, limit)) {
                       entries.push_back(entry_json(entry));
                   }
                   co_return http::make_json(http::status::ok, entries);
               });

    routes.add(http::verb::get, "/api/v1/nodes/{nid}",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   co_return http::make_json(
                       http::status::ok, node_json(co_await get_node(pool, actor, p.at("nid"))));
               });

    routes.add(
        http::verb::patch, "/api/v1/nodes/{nid}",
        [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            const auto body = http::require_object(req);
            node_info node;
            if (const auto* name = body.if_contains("name"); name != nullptr && name->is_string()) {
                node =
                    co_await rename_node(pool, actor, p.at("nid"), std::string{name->get_string()});
            }
            if (const auto* parent = body.if_contains("parent_id");
                parent != nullptr && parent->is_string()) {
                node =
                    co_await move_node(pool, actor, p.at("nid"), std::string{parent->get_string()});
            } else if (const auto* root = body.if_contains("parent_id");
                       root != nullptr && root->is_null()) {
                node = co_await move_node(pool, actor, p.at("nid"), std::nullopt);
            }
            co_return http::make_json(http::status::ok, node_json(node));
        });

    routes.add(http::verb::delete_, "/api/v1/nodes/{nid}",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   co_await trash_node(pool, actor, p.at("nid"));
                   response res{http::status::no_content, 11};
                   res.prepare_payload();
                   co_return res;
               });

    routes.add(http::verb::post, "/api/v1/nodes/{nid}/restore",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   co_return http::make_json(http::status::ok, node_json(co_await restore_node(
                                                                   pool, actor, p.at("nid"))));
               });

    routes.add(http::verb::post, "/api/v1/nodes/{nid}/versions",
               [&pool, &storage, plugins](const request& req,
                                          const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   std::uint64_t size = 0;
                   commit_request commit_req;
                   commit_req.node_id = p.at("nid");
                   commit_req.chunks = parse_manifest(body, size);
                   commit_req.size = size;
                   if (const auto* base = body.if_contains("base_version");
                       base != nullptr && base->is_string()) {
                       commit_req.base_version = std::string{base->get_string()};
                   }
                   const auto result = co_await commit(pool, storage, actor, "", commit_req);
                   co_await run_plugin_on_commit(pool, storage, plugins, actor,
                                                 result.node.space_id, result.node);
                   co_return http::make_json(
                       http::status::created,
                       json::object{{"node", node_json(result.node)},
                                    {"version_id", result.version_id},
                                    {"conflict_copied", result.conflict_copied}});
               });

    routes.add(http::verb::get, "/api/v1/nodes/{nid}/versions",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   json::array versions;
                   for (const auto& version : co_await list_versions(pool, actor, p.at("nid"))) {
                       versions.push_back(json::object{{"id", version.id},
                                                       {"size", version.size},
                                                       {"created_at", version.created_at}});
                   }
                   co_return http::make_json(http::status::ok, versions);
               });

    routes.add(
        http::verb::get, "/api/v1/nodes/{nid}/content",
        [&pool, &storage](const request& req, const params& p) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            const auto content = co_await node_content(pool, storage, actor, p.at("nid"));
            response res{http::status::ok, 11};
            res.set(http::field::content_type, "application/octet-stream");
            res.body().assign(reinterpret_cast<const char*>(content.data()), content.size());
            res.prepare_payload();
            co_return res;
        });

    routes.add(
        http::verb::post, "/api/v1/chunks",
        [&pool, &storage](const request& req, const params&) -> http::net::awaitable<response> {
            const auto hash = req["X-Ether-Blake3"];
            if (hash.empty()) {
                // browser path: server hashes plaintext and reports it back
                const auto actor = co_await auth::require_user(pool, req);
                (void)actor;
                const auto hex = co_await storage.ingest_plain(
                    store::as_bytes(std::string_view{req.body().data(), req.body().size()}));
                co_return http::make_json(http::status::ok, json::object{{"hash", hex}});
            }
            const auto body =
                store::as_bytes(std::string_view{req.body().data(), req.body().size()});
            try {
                co_await storage.ingest_chunk(std::string{hash}, body);
            } catch (const std::runtime_error& err) {
                throw http::http_error{http::status::unprocessable_entity,
                                       "Chunk verification failed", err.what()};
            }
            response res{http::status::no_content, 11};
            res.prepare_payload();
            co_return res;
        });

    routes.add(http::verb::post, "/api/v1/nodes/{nid}/shares",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   std::string perms = "read";
                   if (const auto* value = body.if_contains("perms");
                       value != nullptr && value->is_string()) {
                       perms = std::string{value->get_string()};
                   }
                   std::optional<std::chrono::seconds> ttl;
                   if (const auto* value = body.if_contains("ttl_seconds");
                       value != nullptr && value->is_int64() && value->get_int64() > 0) {
                       ttl = std::chrono::seconds{value->get_int64()};
                   }
                   std::optional<std::string> password;
                   if (const auto* value = body.if_contains("password");
                       value != nullptr && value->is_string()) {
                       password = std::string{value->get_string()};
                   }
                   const auto share =
                       co_await create_share(pool, actor, p.at("nid"), perms, ttl, password);
                   co_return http::make_json(
                       http::status::created,
                       json::object{{"id", share.id},
                                    {"node_id", share.node_id},
                                    {"perms", share.perms},
                                    {"has_password", share.has_password},
                                    {"expires_at", share.expires_at.has_value()
                                                       ? json::value{*share.expires_at}
                                                       : json::value{}},
                                    {"link_token", share.link_token}});
               });

    routes.add(http::verb::get, "/api/v1/nodes/{nid}/shares",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   json::array shares;
                   for (const auto& share : co_await list_shares(pool, actor, p.at("nid"))) {
                       shares.push_back(
                           json::object{{"id", share.id},
                                        {"node_id", share.node_id},
                                        {"perms", share.perms},
                                        {"has_password", share.has_password},
                                        {"expires_at", share.expires_at.has_value()
                                                           ? json::value{*share.expires_at}
                                                           : json::value{}},
                                        {"created_at", share.created_at}});
                   }
                   co_return http::make_json(http::status::ok, shares);
               });

    routes.add(http::verb::delete_, "/api/v1/shares/{id}",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   co_await revoke_share(pool, actor, p.at("id"));
                   response res{http::status::no_content, 11};
                   res.prepare_payload();
                   co_return res;
               });

    routes.add(http::verb::get, "/api/v1/share/{token}",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   std::optional<std::string> password;
                   if (const auto header = req["X-Share-Password"]; !header.empty()) {
                       password = std::string{header};
                   }
                   const auto view = co_await resolve_share(pool, p.at("token"), password);
                   co_return http::make_json(
                       http::status::ok,
                       json::object{{"node", node_json(view.node)},
                                    {"perms", view.share.perms},
                                    {"locked", view.locked},
                                    {"expires_at", view.share.expires_at.has_value()
                                                       ? json::value{*view.share.expires_at}
                                                       : json::value{}}});
               });

    routes.add(http::verb::post, "/api/v1/share/{token}/unlock",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto body = http::require_object(req);
                   const auto password = http::require_string(body, "password");
                   const auto view = co_await unlock_share(pool, p.at("token"), password);
                   co_return http::make_json(http::status::ok,
                                             json::object{{"node", node_json(view.node)},
                                                          {"perms", view.share.perms},
                                                          {"locked", false}});
               });

    routes.add(http::verb::get, "/api/v1/share/{token}/nodes",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   std::optional<std::string> parent;
                   if (const auto value = query_param(req, "parent_id")) {
                       if (*value != "root") {
                           parent = *value;
                       }
                   }
                   std::optional<std::string> password;
                   if (const auto header = req["X-Share-Password"]; !header.empty()) {
                       password = std::string{header};
                   }
                   json::array children;
                   for (const auto& node :
                        co_await share_children(pool, p.at("token"), parent, password)) {
                       children.push_back(node_json(node));
                   }
                   co_return http::make_json(http::status::ok, children);
               });

    routes.add(
        http::verb::get, "/api/v1/share/{token}/nodes/{nid}/content",
        [&pool, &storage](const request& req, const params& p) -> http::net::awaitable<response> {
            std::optional<std::string> password;
            if (const auto header = req["X-Share-Password"]; !header.empty()) {
                password = std::string{header};
            }
            const auto content =
                co_await share_content(pool, storage, p.at("token"), p.at("nid"), password);
            response res{http::status::ok, 11};
            res.set(http::field::content_type, "application/octet-stream");
            res.body().assign(reinterpret_cast<const char*>(content.data()), content.size());
            res.prepare_payload();
            co_return res;
        });

    routes.add(http::verb::get, "/api/v1/spaces/{sid}/search",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto query = query_param(req, "q").value_or("");
                   json::array results;
                   for (const auto& node : co_await search_nodes(pool, actor, p.at("sid"), query)) {
                       results.push_back(node_json(node));
                   }
                   co_return http::make_json(http::status::ok, results);
               });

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
                   const auto principal_type = http::require_string(body, "principal_type");
                   const auto principal = http::require_string(body, "principal");
                   const auto role = http::require_string(body, "role");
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

    routes.add(http::verb::get, "/api/v1/groups/{gid}/members",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   json::array members;
                   for (const auto& member :
                        co_await list_group_members(pool, actor, p.at("gid"))) {
                       members.push_back(json::object{{"user_id", member.user_id},
                                                      {"email", member.email},
                                                      {"added_at", member.added_at}});
                   }
                   co_return http::make_json(http::status::ok, members);
               });

    routes.add(http::verb::post, "/api/v1/groups/{gid}/members",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   const auto member = co_await add_group_member(
                       pool, actor, p.at("gid"), http::require_string(body, "email"));
                   co_return http::make_json(
                       http::status::created,
                       json::object{{"user_id", member.user_id}, {"email", member.email}});
               });

    routes.add(http::verb::delete_, "/api/v1/groups/{gid}/members/{uid}",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   co_await remove_group_member(pool, actor, p.at("gid"), p.at("uid"));
                   response res{http::status::no_content, 11};
                   res.prepare_payload();
                   co_return res;
               });

    // Cheap existence probe so sync clients skip uploading known chunks.
    routes.add(http::verb::head, "/api/v1/chunks/{hash}",
               [&pool](const request&, const params& p) -> http::net::awaitable<response> {
                   auto known = co_await pool.query(
                       "SELECT 1 FROM chunks WHERE hash = decode($1, 'hex')", {p.at("hash")});
                   response res{known.rows.empty() ? http::status::not_found : http::status::ok,
                                11};
                   res.prepare_payload();
                   co_return res;
               });

    routes.add(
        http::verb::get, "/api/v1/plugins",
        [&pool, plugins](const request& req, const params&) -> http::net::awaitable<response> {
            (void)co_await auth::require_user(pool, req);
            json::array out;
            out.push_back(json::object{
                {"kind", "files"}, {"name", "Files"}, {"icon", "folder"}, {"version", 1}});
            if (plugins != nullptr) {
                for (const auto& p : plugins->plugins()) {
                    out.push_back(json::object{{"kind", p.kind},
                                               {"name", p.name},
                                               {"icon", p.icon},
                                               {"version", p.version}});
                }
            }
            co_return http::make_json(http::status::ok, out);
        });

    routes.add(
        http::verb::get, "/api/v1/spaces/{sid}/view",
        [&pool, plugins](const request& req, const params& p) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            const std::string sid = p.at("sid");
            const access_role role = co_await role_on_space(pool, actor, sid);
            if (role < access_role::viewer) {
                auto exists =
                    co_await pool.query("SELECT 1 FROM spaces WHERE id = $1::uuid", {sid});
                if (exists.rows.empty()) {
                    co_return http::make_problem(http::status::not_found, "Space not found");
                }
                co_return http::make_problem(http::status::forbidden, "Forbidden",
                                             "not your space");
            }
            auto srow =
                co_await pool.query("SELECT name, kind FROM spaces WHERE id = $1::uuid", {sid});
            if (srow.rows.empty()) {
                co_return http::make_problem(http::status::not_found, "Space not found");
            }
            const std::string space_name = *srow.rows[0].cells[0];
            const std::string kind = *srow.rows[0].cells[1];
            if (plugins == nullptr || kind == "files" || !plugins->knows_kind(kind)) {
                co_return http::make_problem(http::status::not_found, "No plugin view",
                                             "space kind '" + kind + "' has no plugin view");
            }
            json::object state;
            if (const auto raw_state = query_param(req, "state"); raw_state.has_value()) {
                try {
                    const auto parsed = json::parse(*raw_state);
                    if (parsed.is_object()) {
                        state = parsed.as_object();
                    }
                } catch (const std::exception&) {
                }
            }
            plugin::call_context ctx{
                .space_id = sid,
                .space_name = space_name,
                .user_id = actor.id,
                .user_email = actor.email,
                .role = role_name(role),
                .state = state,
            };
            const auto host = make_plugin_host(pool, sid, actor.id);
            const auto view = plugins->render(kind, ctx, host);
            co_return http::make_json(http::status::ok,
                                      json::object{{"view", view}, {"state", state}});
        });

    routes.add(
        http::verb::post, "/api/v1/spaces/{sid}/action",
        [&pool, plugins](const request& req, const params& p) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            const std::string sid = p.at("sid");
            const access_role role = co_await role_on_space(pool, actor, sid);
            if (role < access_role::viewer) {
                auto exists =
                    co_await pool.query("SELECT 1 FROM spaces WHERE id = $1::uuid", {sid});
                if (exists.rows.empty()) {
                    co_return http::make_problem(http::status::not_found, "Space not found");
                }
                co_return http::make_problem(http::status::forbidden, "Forbidden",
                                             "not your space");
            }
            auto srow =
                co_await pool.query("SELECT name, kind FROM spaces WHERE id = $1::uuid", {sid});
            if (srow.rows.empty()) {
                co_return http::make_problem(http::status::not_found, "Space not found");
            }
            const std::string space_name = *srow.rows[0].cells[0];
            const std::string kind = *srow.rows[0].cells[1];
            if (plugins == nullptr || kind == "files" || !plugins->knows_kind(kind)) {
                co_return http::make_problem(http::status::not_found, "No plugin view");
            }
            const auto body = http::require_object(req);
            const auto action = http::require_string(body, "action");
            json::object payload;
            if (const auto* pl = body.if_contains("payload"); pl != nullptr && pl->is_object()) {
                payload = pl->as_object();
            }
            json::object state;
            if (const auto* st = body.if_contains("state"); st != nullptr && st->is_object()) {
                state = st->as_object();
            }
            plugin::call_context ctx{
                .space_id = sid,
                .space_name = space_name,
                .user_id = actor.id,
                .user_email = actor.email,
                .role = role_name(role),
                .state = state,
            };
            const auto host = make_plugin_host(pool, sid, actor.id);
            const auto res = plugins->on_action(kind, ctx, action, payload, host);
            ctx.state = res.state;
            const auto view = plugins->render(kind, ctx, host);
            co_return http::make_json(
                http::status::ok,
                json::object{{"view", view}, {"state", res.state}, {"toast", res.toast}});
        });

    routes.add(
        http::verb::get, "/api/v1/nodes/{nid}/thumb",
        [&pool, &storage](const request& req, const params& p) -> http::net::awaitable<response> {
            // <img> tags cannot send headers; accept ?token= like the events socket
            std::optional<std::string> bearer;
            const auto auth_header = req[http::field::authorization];
            if (!auth_header.empty()) {
                bearer = std::string{auth_header}.substr(7);
            } else if (const auto query_token = query_param(req, "token");
                       query_token.has_value()) {
                bearer = query_token;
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

    routes.add(http::verb::get, "/api/v1/chunks/{hash}",
               [&storage](const request&, const params& p) -> http::net::awaitable<response> {
                   const auto chunk = co_await storage.get(p.at("hash"));
                   response res{http::status::ok, 11};
                   res.set(http::field::content_type, "application/octet-stream");
                   res.body().assign(reinterpret_cast<const char*>(chunk.data()), chunk.size());
                   res.prepare_payload();
                   co_return res;
               });
}

http::ws_config make_ws_config(db::pool& pool) {
    http::ws_config config;
    config.path = "/api/v1/events";
    config.authorize =
        [&pool](
            const request& req) -> http::net::awaitable<std::optional<std::vector<std::string>>> {
        const auto token = auth::query_token(req);
        if (!token.has_value()) {
            co_return std::nullopt;
        }
        const auto user = co_await auth::resolve_session(pool, *token);
        if (!user.has_value()) {
            co_return std::nullopt;
        }
        const auto parsed = boost::urls::parse_origin_form(req.target());
        if (!parsed.has_value()) {
            co_return std::nullopt;
        }
        std::string space_id;
        for (const auto& param : parsed->params()) {
            if (param.key == "space") {
                space_id = std::string{param.value.begin(), param.value.end()};
            }
        }
        if (space_id.empty()) {
            co_return std::nullopt;
        }
        auto allowed = co_await pool.query(
            "SELECT 1 FROM spaces s WHERE s.id = $1::uuid AND ("
            "  s.owner_id = $2::uuid OR EXISTS ("
            "    SELECT 1 FROM grants g WHERE"
            "      ((g.node_id IS NULL AND g.space_id = s.id)"
            "       OR (g.node_id IS NOT NULL AND g.node_id IN"
            "           (SELECT n.id FROM nodes n WHERE n.space_id = s.id)))"
            "      AND ((g.principal_type = 'user' AND g.principal_id = $2::uuid)"
            "        OR (g.principal_type = 'group' AND g.principal_id IN"
            "            (SELECT group_id FROM group_members WHERE user_id = $2::uuid)))))",
            {space_id, user->id});
        if (allowed.rows.empty()) {
            co_return std::nullopt;
        }
        co_return std::vector<std::string>{space_id};
    };
    return config;
}

} // namespace ether::sync
