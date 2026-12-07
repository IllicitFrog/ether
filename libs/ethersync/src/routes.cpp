#include "ether/sync/routes.hpp"

#include <boost/json.hpp>
#include <boost/url.hpp>
#include <optional>
#include <string>

#include <ether/auth/http.hpp>
#include <ether/http/json.hpp>
#include <ether/http/problem.hpp>
#include <ether/store/hash.hpp>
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
    return json::object{{"id", space.id},
                        {"name", space.name},
                        {"retention_versions", space.retention_versions},
                        {"seq", space.seq},
                        {"created_at", space.created_at}};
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

void wire_sync_routes(http::router& routes, db::pool& pool, store::store& storage) {
    routes.add(http::verb::post, "/api/v1/spaces",
               [&pool](const request& req, const params&) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   const auto name = http::require_string(body, "name");
                   co_return http::make_json(http::status::created,
                                             space_json(co_await create_space(pool, actor, name)));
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
        [&pool, &storage](const request& req, const params& p) -> http::net::awaitable<response> {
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

    routes.add(
        http::verb::post, "/api/v1/nodes/{nid}/versions",
        [&pool, &storage](const request& req, const params& p) -> http::net::awaitable<response> {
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
            co_return http::make_json(http::status::created,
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

    routes.add(http::verb::post, "/api/v1/chunks",
               [&storage](const request& req, const params&) -> http::net::awaitable<response> {
                   const auto hash = req["X-Ether-Blake3"];
                   if (hash.empty()) {
                       throw http::http_error{http::status::bad_request, "Missing X-Blake3 header"};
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
        auto owned =
            co_await pool.query("SELECT 1 FROM spaces WHERE id = $1::uuid AND owner_id = $2::uuid",
                                {space_id, user->id});
        if (owned.rows.empty()) {
            co_return std::nullopt;
        }
        co_return std::vector<std::string>{space_id};
    };
    return config;
}

} // namespace ether::sync
