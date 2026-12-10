#include "ether/sync/routes.hpp"

#include <algorithm>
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
    json::object out{{"id", node.id},
                     {"space_id", node.space_id},
                     {"name", node.name},
                     {"is_dir", node.is_dir},
                     {"size", node.size},
                     {"trashed", node.trashed},
                     {"created_at", node.created_at}};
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
    json::object out{{"grant_id", entry.grant_id},
                     {"space_id", entry.space_id},
                     {"space_name", entry.space_name},
                     {"space_kind", entry.space_kind},
                     {"node_name", entry.node_name},
                     {"is_dir", entry.is_dir},
                     {"size", entry.size},
                     {"role", entry.role},
                     {"owner_email", entry.owner_email}};
    out["group_name"] =
        entry.group_name.has_value() ? json::value{*entry.group_name} : json::value{};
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

// Content types for the download/media route; unknown extensions stay
// generic (browsers download instead of playing).
std::string_view content_mime(std::string_view name) {
    static constexpr std::pair<std::string_view, std::string_view> kTypes[] = {
        {".mp4", "video/mp4"},       {".m4v", "video/mp4"},        {".webm", "video/webm"},
        {".mov", "video/quicktime"}, {".mkv", "video/x-matroska"}, {".jpg", "image/jpeg"},
        {".jpeg", "image/jpeg"},     {".png", "image/png"},        {".gif", "image/gif"},
        {".webp", "image/webp"},     {".bmp", "image/bmp"},        {".pdf", "application/pdf"},
        {".txt", "text/plain"},      {".md", "text/markdown"},
    };
    for (const auto& [ext, type] : kTypes) {
        if (name.size() >= ext.size() && name.substr(name.size() - ext.size()) == ext) {
            return type;
        }
    }
    return "application/octet-stream";
}

} // namespace

namespace {

constexpr std::int64_t kMaxImageBytes = 32 * 1024 * 1024;

// Extracts EXIF for files committed into gallery spaces. Uploads never fail
// because of indexing problems — a bad image just gets no metadata row.
http::net::awaitable<void> index_photo_meta(db::pool& pool, store::store& storage,
                                            const auth::user& actor, const std::string& space_id,
                                            const node_info& node) {
    if (node.is_dir || node.size > kMaxImageBytes || !node.current_version_id.has_value() ||
        !image::image_extension(node.name)) {
        co_return;
    }
    try {
        const auto content = co_await node_content(pool, storage, actor, node.id);
        const auto meta = image::extract_meta(content);
        if (meta.has_value()) {
            co_await upsert_photo_meta(pool, node.id, space_id, *meta);
        }
    } catch (const std::exception& err) {
        spdlog::warn("photo indexing failed for {}: {}", node.name, err.what());
    }
    co_return;
}

json::value post_json(const board_post& post) {
    json::object out{
        {"id", post.id},     {"author_email", post.author_email}, {"title", post.title},
        {"body", post.body}, {"created_at", post.created_at},     {"can_delete", post.can_delete}};
    out["cover_node_id"] =
        post.cover_node_id.has_value() ? json::value{*post.cover_node_id} : json::value{};
    out["parent_id"] = post.parent_id.has_value() ? json::value{*post.parent_id} : json::value{};
    return out;
}

} // namespace

void wire_sync_routes(http::router& routes, db::pool& pool, store::store& storage) {
    routes.add(http::verb::post, "/api/v1/spaces",
               [&pool](const request& req, const params&) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   const auto name = http::require_string(body, "name");
                   std::string kind = "files";
                   if (const auto* value = body.if_contains("kind");
                       value != nullptr && value->is_string()) {
                       kind = std::string{value->get_string()};
                   }
                   co_return http::make_json(
                       http::status::created,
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

    // Deleted-but-recoverable spaces of the caller (inside the grace window).
    routes.add(http::verb::get, "/api/v1/deleted-spaces",
               [&pool](const request& req, const params&) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   json::array out;
                   for (const auto& s : co_await list_deleted_spaces(pool, actor)) {
                       out.push_back(json::object{{"id", s.id},
                                                  {"name", s.name},
                                                  {"kind", s.kind},
                                                  {"deleted_at", s.deleted_at},
                                                  {"days_left", s.days_left}});
                   }
                   co_return http::make_json(http::status::ok, out);
               });

    // Wholesale space reorder: body is {"ids": [...]} naming every live space.
    routes.add(http::verb::put, "/api/v1/spaces/order",
               [&pool](const request& req, const params&) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   const auto* ids = body.if_contains("ids");
                   if (ids == nullptr || !ids->is_array()) {
                       co_return http::make_problem(http::status::bad_request, "Invalid request",
                                                    "expected ids: [space ids in order]");
                   }
                   std::vector<std::string> order;
                   for (const auto& id : ids->as_array()) {
                       if (!id.is_string()) {
                           co_return http::make_problem(http::status::bad_request,
                                                        "Invalid request",
                                                        "expected ids: [space ids in order]");
                       }
                       order.push_back(std::string{id.as_string()});
                   }
                   co_await reorder_spaces(pool, actor, order);
                   json::array out;
                   for (const auto& space : co_await list_spaces(pool, actor)) {
                       out.push_back(space_json(space));
                   }
                   co_return http::make_json(http::status::ok, out);
               });

    routes.add(
        http::verb::delete_, "/api/v1/spaces/{sid}",
        [&pool, &storage](const request& req, const params& p) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            // purge=1 skips the grace window and deletes for good.
            if (query_param(req, "purge").value_or("0") == "1") {
                co_await hard_delete_space(pool, storage, actor, p.at("sid"));
            } else {
                co_await soft_delete_space(pool, actor, p.at("sid"));
            }
            response res{http::status::no_content, 11};
            res.prepare_payload();
            co_return res;
        });

    routes.add(http::verb::post, "/api/v1/spaces/{sid}/restore",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   co_await restore_space(pool, actor, p.at("sid"));
                   response res{http::status::no_content, 11};
                   res.prepare_payload();
                   co_return res;
               });

    routes.add(http::verb::get, "/api/v1/spaces/{sid}",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   // Opening a space consumes its share notifications.
                   co_await consume_notifications(pool, actor, "space", p.at("sid"));
                   co_return http::make_json(
                       http::status::ok, space_json(co_await get_space(pool, actor, p.at("sid"))));
               });

    routes.add(http::verb::patch, "/api/v1/spaces/{sid}",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   co_return http::make_json(
                       http::status::ok,
                       space_json(co_await rename_space(pool, actor, p.at("sid"),
                                                        http::require_string(body, "name"))));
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
            co_await index_photo_meta(pool, storage, actor, p.at("sid"), result.node);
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
                   // include=media joins EXIF onto every listed photo so the
                   // gallery can sort/group without per-node metadata calls.
                   const bool include_media = query_param(req, "include").value_or("") == "media";
                   const auto nodes =
                       co_await list_children(pool, actor, p.at("sid"), parent, trashed);
                   std::map<std::string, stored_photo_meta> media;
                   if (include_media) {
                       media = co_await read_photo_meta_batch(pool, p.at("sid"), nodes);
                   }
                   // Trash listings carry a days-left countdown for the UI.
                   std::map<std::string, int> trash_left;
                   if (trashed) {
                       const int grace = (co_await read_settings(pool)).trash_grace_days;
                       if (grace > 0) {
                           auto rows = co_await pool.query(
                               "SELECT id::text, GREATEST(0, CEIL(EXTRACT(EPOCH FROM (deleted_at "
                               "+ make_interval(days => $1::int) - now())) / 86400))::int::text "
                               "FROM nodes WHERE space_id = $2::uuid AND deleted_at IS NOT NULL",
                               {std::to_string(grace), p.at("sid")});
                           for (const auto& row : rows.rows) {
                               trash_left[*row.cells[0]] = std::stoi(*row.cells[1]);
                           }
                       }
                   }
                   json::array children;
                   for (const auto& node : nodes) {
                       json::value item = node_json(node);
                       if (const auto meta = media.find(node.id); meta != media.end()) {
                           json::object m{{"taken_at", meta->second.taken_at},
                                          {"make", meta->second.make},
                                          {"model", meta->second.model},
                                          {"width", meta->second.width},
                                          {"height", meta->second.height}};
                           m["lat"] = meta->second.lat.has_value() ? json::value{*meta->second.lat}
                                                                   : json::value{};
                           m["lon"] = meta->second.lon.has_value() ? json::value{*meta->second.lon}
                                                                   : json::value{};
                           item.as_object()["media"] = std::move(m);
                       }
                       if (const auto left = trash_left.find(node.id); left != trash_left.end()) {
                           item.as_object()["trash_days_left"] = left->second;
                       }
                       children.push_back(std::move(item));
                   }
                   co_return http::make_json(http::status::ok, children);
               });

    // Universal trash: every trashed node across the caller's spaces.
    routes.add(http::verb::get, "/api/v1/trash",
               [&pool](const request& req, const params&) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   json::array items;
                   for (const auto& entry : co_await list_trash(pool, actor)) {
                       json::value item = node_json(entry.node);
                       item.as_object()["space_name"] = entry.space_name;
                       if (entry.days_left >= 0) {
                           item.as_object()["trash_days_left"] = entry.days_left;
                       }
                       items.push_back(std::move(item));
                   }
                   co_return http::make_json(http::status::ok, items);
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

    routes.add(
        http::verb::delete_, "/api/v1/nodes/{nid}",
        [&pool, &storage](const request& req, const params& p) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            // purge=1 deletes a trashed item for good, skipping the
            // trash retention window.
            if (query_param(req, "purge").value_or("0") == "1") {
                co_await hard_delete_node(pool, storage, actor, p.at("nid"));
            } else {
                co_await trash_node(pool, actor, p.at("nid"));
            }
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
            co_await index_photo_meta(pool, storage, actor, result.node.space_id, result.node);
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
            // Media elements cannot send headers; accept ?token= like the
            // thumb route (gallery lightbox <video> playback).
            std::optional<std::string> bearer;
            const auto auth_header = req[http::field::authorization];
            if (!auth_header.empty()) {
                bearer = std::string{auth_header}.substr(7);
            } else if (const auto query_token = query_param(req, "token");
                       query_token.has_value()) {
                bearer = query_token;
            }
            const auto actor = co_await auth::resolve_session(pool, bearer.value_or(""));
            if (!actor.has_value()) {
                co_return http::make_problem(http::status::unauthorized, "Missing bearer token");
            }
            const auto content = co_await node_content(pool, storage, *actor, p.at("nid"));
            const node_info node = co_await get_node(pool, *actor, p.at("nid"));
            response res{http::status::ok, 11};
            // Media elements refuse to play unknown types; map common ones.
            res.set(http::field::content_type, content_mime(node.name));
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

    // ---- native spaces: message board & photo metadata -------------------------

    routes.add(http::verb::get, "/api/v1/spaces/{sid}/posts",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   // Opening the board consumes its thread notifications.
                   co_await consume_notifications(pool, actor, "board", p.at("sid"));
                   json::array out;
                   for (const auto& post : co_await list_posts(pool, actor, p.at("sid"))) {
                       out.push_back(post_json(post));
                   }
                   co_return http::make_json(http::status::ok, out);
               });

    routes.add(
        http::verb::post, "/api/v1/spaces/{sid}/posts",
        [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            const auto body = http::require_object(req);
            std::string title;
            if (const auto* value = body.if_contains("title");
                value != nullptr && value->is_string()) {
                title = std::string{value->get_string()};
            }
            std::optional<std::string> parent;
            if (const auto* value = body.if_contains("parent_id");
                value != nullptr && value->is_string()) {
                parent = std::string{value->get_string()};
            }
            std::optional<std::string> cover;
            if (const auto* value = body.if_contains("cover_node_id");
                value != nullptr && value->is_string()) {
                cover = std::string{value->get_string()};
            }
            co_return http::make_json(
                http::status::created,
                post_json(co_await create_post(pool, actor, p.at("sid"), title,
                                               http::require_string(body, "body"), parent, cover)));
        });

    routes.add(http::verb::delete_, "/api/v1/spaces/{sid}/posts/{pid}",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   co_await delete_post(pool, actor, p.at("sid"), p.at("pid"));
                   response res{http::status::no_content, 11};
                   res.prepare_payload();
                   co_return res;
               });

    // ---- calendar spaces: events & date polls ---------------------------------

    auto event_json = [](const calendar_event& ev) {
        json::object out{{"id", ev.id},
                         {"title", ev.title},
                         {"description", ev.description},
                         {"starts_at", ev.starts_at},
                         {"all_day", ev.all_day},
                         {"author_email", ev.author_email},
                         {"created_at", ev.created_at},
                         {"can_delete", ev.can_delete}};
        out["ends_at"] = ev.ends_at.has_value() ? json::value{*ev.ends_at} : json::value{};
        return out;
    };

    auto poll_json = [](const calendar_poll& poll) {
        json::array options;
        for (const auto& option : poll.options) {
            json::array voters;
            for (const auto& voter : option.voters) {
                voters.push_back(json::value{voter});
            }
            options.push_back(json::object{
                {"id", option.id}, {"date", option.date}, {"voters", std::move(voters)}});
        }
        return json::object{{"id", poll.id},
                            {"question", poll.question},
                            {"author_email", poll.author_email},
                            {"created_at", poll.created_at},
                            {"closed", poll.closed},
                            {"can_delete", poll.can_delete},
                            {"options", std::move(options)}};
    };

    routes.add(
        http::verb::get, "/api/v1/spaces/{sid}/calendar/events",
        [&pool, event_json](const request& req, const params& p) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            json::array out;
            for (const auto& ev : co_await list_events(pool, actor, p.at("sid"))) {
                out.push_back(event_json(ev));
            }
            co_return http::make_json(http::status::ok, out);
        });

    routes.add(
        http::verb::post, "/api/v1/spaces/{sid}/calendar/events",
        [&pool, event_json](const request& req, const params& p) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            const auto body = http::require_object(req);
            std::optional<std::string> ends_at;
            if (const auto* value = body.if_contains("ends_at");
                value != nullptr && value->is_string() && !value->get_string().empty()) {
                ends_at = std::string{value->get_string()};
            }
            bool all_day = false;
            if (const auto* value = body.if_contains("all_day"); value != nullptr) {
                all_day = value->is_bool() && value->as_bool();
            }
            std::string description;
            if (const auto* value = body.if_contains("description");
                value != nullptr && value->is_string()) {
                description = std::string{value->get_string()};
            }
            co_return http::make_json(
                http::status::created,
                event_json(co_await create_event(
                    pool, actor, p.at("sid"), http::require_string(body, "title"), description,
                    http::require_string(body, "starts_at"), ends_at, all_day)));
        });

    routes.add(http::verb::delete_, "/api/v1/spaces/{sid}/calendar/events/{eid}",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   co_await delete_event(pool, actor, p.at("sid"), p.at("eid"));
                   response res{http::status::no_content, 11};
                   res.prepare_payload();
                   co_return res;
               });

    routes.add(
        http::verb::get, "/api/v1/spaces/{sid}/calendar/polls",
        [&pool, poll_json](const request& req, const params& p) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            json::array out;
            for (const auto& poll : co_await list_polls(pool, actor, p.at("sid"))) {
                out.push_back(poll_json(poll));
            }
            co_return http::make_json(http::status::ok, out);
        });

    routes.add(
        http::verb::post, "/api/v1/spaces/{sid}/calendar/polls",
        [&pool, poll_json](const request& req, const params& p) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            const auto body = http::require_object(req);
            std::vector<std::string> dates;
            if (const auto* value = body.if_contains("dates");
                value != nullptr && value->is_array()) {
                for (const auto& date : value->as_array()) {
                    if (date.is_string()) {
                        dates.push_back(std::string{date.as_string()});
                    }
                }
            }
            co_return http::make_json(
                http::status::created,
                poll_json(co_await create_poll(pool, actor, p.at("sid"),
                                               http::require_string(body, "question"), dates)));
        });

    routes.add(http::verb::delete_, "/api/v1/spaces/{sid}/calendar/polls/{pid}",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   co_await delete_poll(pool, actor, p.at("sid"), p.at("pid"));
                   response res{http::status::no_content, 11};
                   res.prepare_payload();
                   co_return res;
               });

    routes.add(http::verb::post, "/api/v1/spaces/{sid}/calendar/polls/{pid}/votes",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   std::vector<std::string> option_ids;
                   if (const auto* value = body.if_contains("option_ids");
                       value != nullptr && value->is_array()) {
                       for (const auto& id : value->as_array()) {
                           if (id.is_string()) {
                               option_ids.push_back(std::string{id.as_string()});
                           }
                       }
                   }
                   co_await set_poll_votes(pool, actor, p.at("sid"), p.at("pid"), option_ids);
                   response res{http::status::no_content, 11};
                   res.prepare_payload();
                   co_return res;
               });

    routes.add(http::verb::patch, "/api/v1/spaces/{sid}/calendar/polls/{pid}",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   const auto* closed = body.if_contains("closed");
                   if (closed == nullptr || !closed->is_bool()) {
                       co_return http::make_problem(http::status::bad_request, "Invalid request",
                                                    "closed must be a boolean");
                   }
                   co_await set_poll_closed(pool, actor, p.at("sid"), p.at("pid"),
                                            closed->as_bool());
                   co_return http::make_json(http::status::ok, json::object{{"ok", true}});
               });

    // ---- recipe book spaces: recipes, books, scraping -------------------------

    const auto json_list = [](const std::vector<std::string>& items) {
        json::array out;
        for (const auto& item : items) {
            out.push_back(json::value{item});
        }
        return out;
    };

    const auto nutrition_json = [](const std::vector<std::pair<std::string, std::string>>& rows) {
        json::array out;
        for (const auto& [label, value] : rows) {
            out.push_back(json::object{{"label", label}, {"value", value}});
        }
        return out;
    };

    auto recipe_json = [json_list, nutrition_json](const recipe& r) {
        json::object out{{"id", r.id},
                         {"title", r.title},
                         {"description", r.description},
                         {"ingredients", json_list(r.ingredients)},
                         {"steps", json_list(r.steps)},
                         {"tags", json_list(r.tags)},
                         {"book_ids", json_list(r.book_ids)},
                         {"servings", r.servings},
                         {"source_url", r.source_url},
                         {"image_urls", json_list(r.image_urls)},
                         {"nutrition", nutrition_json(r.nutrition)},
                         {"author_email", r.author_email},
                         {"created_at", r.created_at},
                         {"can_delete", r.can_delete},
                         {"can_edit", r.can_edit}};
        out["prep_minutes"] =
            r.prep_minutes.has_value() ? json::value{*r.prep_minutes} : json::value{};
        out["cook_minutes"] =
            r.cook_minutes.has_value() ? json::value{*r.cook_minutes} : json::value{};
        return out;
    };

    const auto string_list_from = [](const json::object& body, const char* key,
                                     std::vector<std::string>& out) {
        const auto* value = body.if_contains(key);
        if (value == nullptr || !value->is_array()) {
            return;
        }
        for (const auto& item : value->as_array()) {
            if (item.is_string()) {
                out.push_back(std::string{item.as_string()});
            }
        }
    };

    const auto recipe_input_from = [&string_list_from](const json::object& body) -> recipe_input {
        recipe_input input;
        string_list_from(body, "book_ids", input.book_ids);
        if (const auto* value = body.if_contains("description");
            value != nullptr && value->is_string()) {
            input.description = std::string{value->get_string()};
        }
        string_list_from(body, "ingredients", input.ingredients);
        string_list_from(body, "steps", input.steps);
        string_list_from(body, "tags", input.tags);
        if (const auto* value = body.if_contains("servings");
            value != nullptr && value->is_string()) {
            input.servings = std::string{value->get_string()};
        }
        const auto minutes = [&body](const char* key) -> std::optional<int> {
            const auto* value = body.if_contains(key);
            if (value == nullptr || !value->is_int64() || value->as_int64() <= 0 ||
                value->as_int64() > 100000) {
                return std::nullopt;
            }
            return static_cast<int>(value->as_int64());
        };
        input.prep_minutes = minutes("prep_minutes");
        input.cook_minutes = minutes("cook_minutes");
        if (const auto* value = body.if_contains("source_url");
            value != nullptr && value->is_string()) {
            input.source_url = std::string{value->get_string()};
        }
        string_list_from(body, "image_urls", input.image_urls);
        const auto* nutrition = body.if_contains("nutrition");
        if (nutrition != nullptr && nutrition->is_array()) {
            for (const auto& item : nutrition->as_array()) {
                if (!item.is_object()) {
                    continue;
                }
                const auto& obj = item.as_object();
                const auto* label = obj.if_contains("label");
                const auto* value = obj.if_contains("value");
                if (label != nullptr && value != nullptr && label->is_string() &&
                    value->is_string()) {
                    input.nutrition.emplace_back(std::string{label->get_string()},
                                                 std::string{value->get_string()});
                }
            }
        }
        return input;
    };

    routes.add(http::verb::get, "/api/v1/spaces/{sid}/recipes",
               [&pool, recipe_json](const request& req,
                                    const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   std::string q, tag, book;
                   if (const auto value = query_param(req, "q"); value.has_value()) {
                       q = *value;
                   }
                   if (const auto value = query_param(req, "tag"); value.has_value()) {
                       tag = *value;
                   }
                   if (const auto value = query_param(req, "book"); value.has_value()) {
                       book = *value;
                   }
                   json::array out;
                   for (const auto& r :
                        co_await list_recipes(pool, actor, p.at("sid"), q, tag, book)) {
                       out.push_back(recipe_json(r));
                   }
                   co_return http::make_json(http::status::ok, out);
               });

    routes.add(http::verb::post, "/api/v1/spaces/{sid}/recipes",
               [&pool, recipe_json, recipe_input_from](
                   const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   recipe_input input = recipe_input_from(body);
                   input.title = http::require_string(body, "title");
                   co_return http::make_json(
                       http::status::created,
                       recipe_json(co_await create_recipe(pool, actor, p.at("sid"), input)));
               });

    routes.add(http::verb::get, "/api/v1/spaces/{sid}/recipes/{rid}",
               [&pool, recipe_json](const request& req,
                                    const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   co_return http::make_json(
                       http::status::ok,
                       recipe_json(co_await get_recipe(pool, actor, p.at("sid"), p.at("rid"))));
               });

    routes.add(http::verb::put, "/api/v1/spaces/{sid}/recipes/{rid}",
               [&pool, &storage, recipe_json, recipe_input_from](
                   const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   recipe_input input = recipe_input_from(body);
                   input.title = http::require_string(body, "title");
                   co_return http::make_json(
                       http::status::ok,
                       recipe_json(co_await update_recipe(pool, storage, actor, p.at("sid"),
                                                          p.at("rid"), input)));
               });

    routes.add(
        http::verb::delete_, "/api/v1/spaces/{sid}/recipes/{rid}",
        [&pool, &storage](const request& req, const params& p) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            co_await delete_recipe(pool, storage, actor, p.at("sid"), p.at("rid"));
            response res{http::status::no_content, 11};
            res.prepare_payload();
            co_return res;
        });

    routes.add(
        http::verb::post, "/api/v1/spaces/{sid}/recipe-images",
        [&pool, &storage](const request& req, const params& p) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            std::string mime{req[http::field::content_type]};
            if (const auto semicolon = mime.find(';'); semicolon != std::string::npos) {
                mime.resize(semicolon);
            }
            const auto image = co_await upload_recipe_image(
                pool, storage, actor, p.at("sid"), mime,
                store::as_bytes(std::string_view{req.body().data(), req.body().size()}));
            co_return http::make_json(
                http::status::created,
                json::object{{"id", image.id},
                             {"mime", image.mime},
                             {"size", image.size},
                             {"url", "/api/v1/spaces/" + std::string{p.at("sid")} +
                                         "/recipe-images/" + image.id}});
        });

    routes.add(
        http::verb::get, "/api/v1/spaces/{sid}/recipe-images/{iid}",
        [&pool, &storage](const request& req, const params& p) -> http::net::awaitable<response> {
            // <img> tags cannot send headers; accept ?token= like node content.
            std::optional<std::string> bearer;
            const auto auth_header = req[http::field::authorization];
            if (!auth_header.empty()) {
                bearer = std::string{auth_header}.substr(7);
            } else if (const auto query_token = query_param(req, "token");
                       query_token.has_value()) {
                bearer = query_token;
            }
            const auto actor = co_await auth::resolve_session(pool, bearer.value_or(""));
            if (!actor.has_value()) {
                co_return http::make_problem(http::status::unauthorized, "Missing bearer token");
            }
            const auto content =
                co_await recipe_image_content(pool, storage, *actor, p.at("sid"), p.at("iid"));
            response res{http::status::ok, 11};
            res.set(http::field::content_type, content.mime);
            res.body().assign(reinterpret_cast<const char*>(content.bytes.data()),
                              content.bytes.size());
            res.prepare_payload();
            co_return res;
        });

    routes.add(
        http::verb::post, "/api/v1/spaces/{sid}/recipes/scrape",
        [&pool, &storage, recipe_json,
         recipe_input_from](const request& req, const params& p) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            const auto body = http::require_object(req);
            const auto url = http::require_string(body, "url");
            const auto scraped = co_await scrape_recipe(url);
            if (!scraped.found) {
                co_return http::make_problem(http::status::unprocessable_entity,
                                             "Could not scrape a recipe", scraped.error);
            }
            recipe_input input = recipe_input_from(body);
            input.title = scraped.title;
            input.ingredients = scraped.ingredients;
            input.steps = scraped.steps;
            input.servings = scraped.servings;
            if (scraped.prep_minutes > 0) {
                input.prep_minutes = scraped.prep_minutes;
            }
            if (scraped.cook_minutes > 0) {
                input.cook_minutes = scraped.cook_minutes;
            }
            input.source_url = std::string{url};
            input.image_urls = scraped.image_urls;
            input.nutrition = scraped.nutrition;
            for (auto& tag : scraped.tags) {
                // Keywords arrive free-form: split on commas, normalize.
                std::string lower_tag;
                for (const char c : tag) {
                    if (c == ',') {
                        if (!lower_tag.empty()) {
                            input.tags.push_back(lower_tag);
                            lower_tag.clear();
                        }
                    } else if (std::isalnum(static_cast<unsigned char>(c)) || c == ' ' ||
                               c == '-') {
                        lower_tag.push_back(
                            static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
                    }
                }
                if (!lower_tag.empty()) {
                    input.tags.push_back(lower_tag);
                }
            }
            input.tags.erase(std::unique(input.tags.begin(), input.tags.end()), input.tags.end());
            if (input.tags.size() > 20) {
                input.tags.resize(20);
            }
            // Recipe-site CDNs routinely block browser hotlinks: pull the
            // first few pictures into the space so they always render. Any
            // that fail to download stay as external links.
            constexpr std::size_t kDownload = 3;
            std::vector<std::string> stored;
            for (std::size_t i = 0; i < input.image_urls.size(); i++) {
                const std::string& url = input.image_urls[i];
                if (i >= kDownload) {
                    stored.push_back(url);
                    continue;
                }
                const auto fetched = co_await fetch_recipe_image(url);
                bool saved = false;
                if (fetched.has_value() && fetched->mime.starts_with("image/")) {
                    try {
                        const auto image = co_await upload_recipe_image(
                            pool, storage, actor, p.at("sid"), fetched->mime,
                            store::as_bytes(std::string_view{fetched->bytes}));
                        stored.push_back("/api/v1/spaces/" + std::string{p.at("sid")} +
                                         "/recipe-images/" + image.id);
                        saved = true;
                    } catch (const http::http_error&) {
                        saved = false; // too big or unsupported: keep the link
                    }
                }
                if (!saved) {
                    stored.push_back(url);
                }
            }
            input.image_urls = std::move(stored);
            co_return http::make_json(http::status::created, recipe_json(co_await create_recipe(
                                                                 pool, actor, p.at("sid"), input)));
        });

    routes.add(http::verb::get, "/api/v1/spaces/{sid}/recipe-books",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   json::array out;
                   for (const auto& book : co_await list_recipe_books(pool, actor, p.at("sid"))) {
                       out.push_back(json::object{
                           {"id", book.id}, {"name", book.name}, {"recipes", book.recipes}});
                   }
                   co_return http::make_json(http::status::ok, out);
               });

    routes.add(http::verb::get, "/api/v1/spaces/{sid}/recipe-tags",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   json::array out;
                   for (const auto& usage : co_await list_recipe_tags(pool, actor, p.at("sid"))) {
                       out.push_back(json::object{{"tag", usage.tag}, {"recipes", usage.recipes}});
                   }
                   co_return http::make_json(http::status::ok, out);
               });

    routes.add(http::verb::post, "/api/v1/spaces/{sid}/recipe-tags/rename",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   const auto affected = co_await rename_recipe_tag(
                       pool, actor, p.at("sid"), http::require_string(body, "from"),
                       http::require_string(body, "to"));
                   co_return http::make_json(http::status::ok, json::object{{"renamed", affected}});
               });

    routes.add(http::verb::post, "/api/v1/spaces/{sid}/recipe-tags/delete",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   const auto affected = co_await delete_recipe_tag(
                       pool, actor, p.at("sid"), http::require_string(body, "tag"));
                   co_return http::make_json(http::status::ok, json::object{{"deleted", affected}});
               });

    routes.add(
        http::verb::post, "/api/v1/spaces/{sid}/recipe-books",
        [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            const auto body = http::require_object(req);
            const auto book = co_await create_recipe_book(pool, actor, p.at("sid"),
                                                          http::require_string(body, "name"));
            co_return http::make_json(
                http::status::created,
                json::object{{"id", book.id}, {"name", book.name}, {"recipes", book.recipes}});
        });

    // ---- private messages -------------------------------------------------------

    const auto convo_json = [](const conversation_summary& c) {
        json::array members;
        for (const auto& member : c.members) {
            members.push_back(json::object{
                {"id", member.user_id}, {"email", member.email}, {"read_at", member.read_at}});
        }
        return json::object{{"id", c.id},
                            {"kind", c.kind},
                            {"title", c.title},
                            {"last_body", c.last_body},
                            {"last_at", c.last_at},
                            {"unread", c.unread},
                            {"members", std::move(members)}};
    };

    routes.add(
        http::verb::get, "/api/v1/messages",
        [&pool, convo_json](const request& req, const params&) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            json::array out;
            for (const auto& convo : co_await list_conversations(pool, actor)) {
                out.push_back(convo_json(convo));
            }
            co_return http::make_json(http::status::ok, out);
        });

    routes.add(
        http::verb::post, "/api/v1/messages",
        [&pool, convo_json](const request& req, const params&) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            const auto body = http::require_object(req);
            std::vector<std::string> member_ids;
            if (const auto* value = body.if_contains("member_ids");
                value != nullptr && value->is_array()) {
                for (const auto& id : value->as_array()) {
                    if (id.is_string()) {
                        member_ids.push_back(std::string{id.as_string()});
                    }
                }
            }
            if (member_ids.empty()) {
                co_return http::make_problem(http::status::bad_request, "Invalid request",
                                             "member_ids must list at least one user");
            }
            std::string title;
            if (const auto* value = body.if_contains("title");
                value != nullptr && value->is_string()) {
                title = std::string{value->get_string()};
            }
            bool existing = false;
            const auto convo =
                co_await create_conversation(pool, actor, member_ids, title, &existing);
            co_return http::make_json(existing ? http::status::ok : http::status::created,
                                      convo_json(convo));
        });

    routes.add(http::verb::get, "/api/v1/messages/{cid}",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   json::array out;
                   for (const auto& message : co_await list_messages(pool, actor, p.at("cid"))) {
                       out.push_back(json::object{{"id", message.id},
                                                  {"sender_id", message.sender_id},
                                                  {"sender_email", message.sender_email},
                                                  {"body", message.body},
                                                  {"iv", message.iv},
                                                  {"created_at", message.created_at}});
                   }
                   co_return http::make_json(http::status::ok, out);
               });

    routes.add(http::verb::post, "/api/v1/messages/{cid}",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   const auto message = co_await send_message(pool, actor, p.at("cid"),
                                                              http::require_string(body, "body"),
                                                              http::require_string(body, "iv"));
                   co_return http::make_json(http::status::created,
                                             json::object{{"id", message.id},
                                                          {"sender_id", message.sender_id},
                                                          {"sender_email", message.sender_email},
                                                          {"body", message.body},
                                                          {"iv", message.iv},
                                                          {"created_at", message.created_at}});
               });

    routes.add(http::verb::post, "/api/v1/messages/{cid}/read",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   co_await mark_conversation_read(pool, actor, p.at("cid"));
                   co_return http::make_json(http::status::ok, json::object{{"ok", true}});
               });

    routes.add(http::verb::delete_, "/api/v1/messages/{cid}",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   co_await leave_conversation(pool, actor, p.at("cid"));
                   response res{http::status::no_content, 11};
                   res.prepare_payload();
                   co_return res;
               });

    routes.add(http::verb::post, "/api/v1/messages/{cid}/members",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   co_await add_conversation_member(pool, actor, p.at("cid"),
                                                    http::require_string(body, "user_id"));
                   co_return http::make_json(http::status::ok, json::object{{"ok", true}});
               });

    // ---- chat end-to-end encryption (blobs only, like the vault) -----------------

    routes.add(http::verb::get, "/api/v1/chat/identity",
               [&pool](const request& req, const params&) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto identity = co_await get_chat_identity(pool, actor);
                   if (!identity.has_value()) {
                       co_return http::make_problem(http::status::not_found, "No chat identity");
                   }
                   co_return http::make_json(http::status::ok,
                                             json::object{{"public_key", identity->public_key},
                                                          {"blob", identity->blob},
                                                          {"iv", identity->iv}});
               });

    routes.add(http::verb::put, "/api/v1/chat/identity",
               [&pool](const request& req, const params&) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   const auto public_key = http::require_string(body, "public_key");
                   if (public_key.empty() || public_key.size() > 4096) {
                       co_return http::make_problem(http::status::bad_request, "Invalid key");
                   }
                   std::string blob, iv;
                   if (const auto* value = body.if_contains("blob");
                       value != nullptr && value->is_string()) {
                       blob = std::string{value->get_string()};
                   }
                   if (const auto* value = body.if_contains("iv");
                       value != nullptr && value->is_string()) {
                       iv = std::string{value->get_string()};
                   }
                   // Chat keys are always vault-sealed; device-only keys are
                   // not a thing (no vault — no chat).
                   if (blob.empty() || iv.empty()) {
                       co_return http::make_problem(http::status::bad_request,
                                                    "Chat key must be vault-sealed",
                                                    "blob and iv carry the sealed private key");
                   }
                   co_await put_chat_identity(pool, actor, public_key, blob, iv);
                   co_return http::make_json(http::status::ok, json::object{{"ok", true}});
               });

    routes.add(http::verb::get, "/api/v1/conversations/{cid}/member-keys",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   json::array out;
                   for (const auto& key :
                        co_await list_conversation_member_keys(pool, actor, p.at("cid"))) {
                       out.push_back(json::object{{"user_id", key.user_id},
                                                  {"email", key.email},
                                                  {"public_key", key.public_key}});
                   }
                   co_return http::make_json(http::status::ok, out);
               });

    routes.add(http::verb::get, "/api/v1/conversations/{cid}/keys",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   json::array out;
                   for (const auto& bag :
                        co_await list_conversation_keys(pool, actor, p.at("cid"))) {
                       out.push_back(json::object{{"user_id", bag.user_id},
                                                  {"wrapped_by", bag.wrapped_by},
                                                  {"blob", bag.blob},
                                                  {"iv", bag.iv}});
                   }
                   co_return http::make_json(http::status::ok, out);
               });

    // Replaces the whole bag set (create, rotation on membership change, import).
    // `expected` is the member set the rotator saw; a mismatch is a 409 so
    // concurrent rotators cannot clobber each other's differently keyed wraps.
    routes.add(http::verb::put, "/api/v1/conversations/{cid}/keys",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   const auto* bags = body.if_contains("bags");
                   if (bags == nullptr || !bags->is_array() || bags->as_array().size() > 64) {
                       co_return http::make_problem(http::status::bad_request, "Invalid request",
                                                    "bags must be an array (max 64)");
                   }
                   std::optional<std::vector<std::string>> expected;
                   if (const auto* value = body.if_contains("expected");
                       value != nullptr && value->is_array()) {
                       expected = std::vector<std::string>{};
                       for (const auto& id : value->as_array()) {
                           if (id.is_string()) {
                               expected->push_back(std::string{id.as_string()});
                           }
                       }
                   }
                   std::vector<std::pair<std::string, key_bag>> parsed;
                   for (const auto& value : bags->as_array()) {
                       if (!value.is_object()) {
                           co_return http::make_problem(http::status::bad_request, "Invalid bag");
                       }
                       const auto& obj = value.as_object();
                       const auto* user_id = obj.if_contains("user_id");
                       const auto* blob = obj.if_contains("blob");
                       const auto* iv = obj.if_contains("iv");
                       if (user_id == nullptr || !user_id->is_string() || blob == nullptr ||
                           !blob->is_string() || iv == nullptr || !iv->is_string()) {
                           co_return http::make_problem(http::status::bad_request, "Invalid bag");
                       }
                       parsed.emplace_back(std::string{user_id->as_string()},
                                           key_bag{.user_id = std::string{user_id->as_string()},
                                                   .wrapped_by = actor.id,
                                                   .blob = std::string{blob->as_string()},
                                                   .iv = std::string{iv->as_string()}});
                   }
                   co_await put_conversation_keys(pool, actor, p.at("cid"), parsed, expected);
                   co_return http::make_json(http::status::ok, json::object{{"ok", true}});
               });

    // Legacy import: plaintext rows, only for a not-yet-encrypted conversation.
    routes.add(http::verb::get, "/api/v1/conversations/{cid}/legacy",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   json::array out;
                   for (const auto& message :
                        co_await list_conversation_legacy(pool, actor, p.at("cid"))) {
                       out.push_back(json::object{{"id", message.id},
                                                  {"sender_id", message.sender_id},
                                                  {"sender_email", message.sender_email},
                                                  {"body", message.body},
                                                  {"created_at", message.created_at}});
                   }
                   co_return http::make_json(http::status::ok, out);
               });

    routes.add(
        http::verb::post, "/api/v1/conversations/{cid}/reseed",
        [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            const auto body = http::require_object(req);
            const auto* messages = body.if_contains("messages");
            const auto* bags = body.if_contains("bags");
            if (messages == nullptr || !messages->is_array() || messages->as_array().size() > 500 ||
                bags == nullptr || !bags->is_array() || bags->as_array().empty()) {
                co_return http::make_problem(http::status::bad_request, "Invalid request",
                                             "messages (max 500) and bags are required");
            }
            std::vector<message_row> parsed_messages;
            for (const auto& value : messages->as_array()) {
                if (!value.is_object()) {
                    co_return http::make_problem(http::status::bad_request, "Invalid message");
                }
                const auto& obj = value.as_object();
                parsed_messages.push_back(
                    message_row{.id = std::string{obj.at("id").as_string()},
                                .sender_id = {},
                                .sender_email = {},
                                .body = std::string{obj.at("body").as_string()},
                                .iv = std::string{obj.at("iv").as_string()},
                                .created_at = {}});
            }
            std::vector<key_bag> parsed_bags;
            for (const auto& value : bags->as_array()) {
                if (!value.is_object()) {
                    co_return http::make_problem(http::status::bad_request, "Invalid bag");
                }
                const auto& obj = value.as_object();
                parsed_bags.push_back(key_bag{.user_id = std::string{obj.at("user_id").as_string()},
                                              .wrapped_by = actor.id,
                                              .blob = std::string{obj.at("blob").as_string()},
                                              .iv = std::string{obj.at("iv").as_string()}});
            }
            co_await reseed_conversation(pool, actor, p.at("cid"), parsed_messages, parsed_bags);
            co_return http::make_json(http::status::ok, json::object{{"ok", true}});
        });

    // ---- notifications ----------------------------------------------------------

    routes.add(http::verb::get, "/api/v1/notifications",
               [&pool](const request& req, const params&) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   json::array out;
                   for (const auto& note : co_await list_notifications(pool, actor)) {
                       out.push_back(json::object{{"id", note.id},
                                                  {"kind", note.kind},
                                                  {"title", note.title},
                                                  {"body", note.body},
                                                  {"link", note.link},
                                                  {"unread", note.unread},
                                                  {"created_at", note.created_at}});
                   }
                   co_return http::make_json(http::status::ok, out);
               });

    routes.add(http::verb::get, "/api/v1/notifications/unread-count",
               [&pool](const request& req, const params&) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   co_return http::make_json(
                       http::status::ok,
                       json::object{{"count", co_await unread_notification_count(pool, actor)}});
               });

    routes.add(http::verb::post, "/api/v1/notifications/read",
               [&pool](const request& req, const params&) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   co_await mark_notifications_read(pool, actor);
                   co_return http::make_json(http::status::ok, json::object{{"ok", true}});
               });

    routes.add(http::verb::delete_, "/api/v1/notifications/{id}",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   co_await delete_notification(pool, actor, p.at("id"));
                   response res{http::status::no_content, 11};
                   res.prepare_payload();
                   co_return res;
               });

    routes.add(http::verb::delete_, "/api/v1/notifications",
               [&pool](const request& req, const params&) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   co_await clear_notifications(pool, actor);
                   response res{http::status::no_content, 11};
                   res.prepare_payload();
                   co_return res;
               });

    // ---- blocks -----------------------------------------------------------------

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
                                                  {"email", block.email},
                                                  {"created_at", block.created_at}});
                   }
                   co_return http::make_json(http::status::ok, out);
               });

    routes.add(http::verb::post, "/api/v1/blocks",
               [&pool](const request& req, const params&) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   const auto entry =
                       co_await block_user(pool, actor, http::require_string(body, "email"));
                   co_return http::make_json(http::status::created,
                                             json::object{{"user_id", entry.user_id},
                                                          {"email", entry.email},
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
        co_await pool.query(
            "INSERT INTO audit_log (actor_id, actor_email, action, target, detail) "
            "VALUES ($1::uuid, $2, $3, $4, $5::jsonb)",
            {actor.id, actor.email, std::move(action), std::move(target), json::serialize(detail)});
        co_return;
    };

    routes.add(http::verb::get, "/api/v1/admin/stats",
               [&pool, require_admin](const request& req,
                                      const params&) -> http::net::awaitable<response> {
                   (void)co_await require_admin(req);
                   auto row = co_await pool.query(
                       "SELECT (SELECT count(*) FROM users)::text, "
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

    // Directory of active accounts on this instance (for sharing & group dropdowns).
    routes.add(http::verb::get, "/api/v1/users",
               [&pool](const request& req, const params&) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   auto rows =
                       co_await pool.query("SELECT id::text, email::text FROM users "
                                           "WHERE NOT disabled AND approved AND deleted_at IS NULL "
                                           "AND id <> $1::uuid ORDER BY email",
                                           {actor.id});
                   json::array out;
                   for (const auto& r : rows.rows) {
                       out.push_back(json::object{{"id", *r.cells[0]}, {"email", *r.cells[1]}});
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
                "SELECT u.id::text, u.email::text, u.role::text, u.disabled::int::text, "
                "u.quota_bytes::text, u.used_bytes::text, u.created_at::text, "
                "u.approved::int::text, u.deleted_at::text, "
                "EXISTS (SELECT 1 FROM vaults v WHERE v.user_id = u.id)::int::text, "
                "CASE WHEN u.deleted_at IS NULL THEN NULL ELSE "
                "GREATEST(0, CEIL(EXTRACT(EPOCH FROM "
                "(u.deleted_at + ($1::int * interval '1 day') - now())) / 86400))::int::text END "
                "FROM users u ORDER BY u.approved ASC, u.deleted_at NULLS FIRST, u.created_at",
                {std::to_string(grace)});
            json::array out;
            for (const auto& r : rows.rows) {
                json::object item{{"id", *r.cells[0]},
                                  {"email", *r.cells[1]},
                                  {"role", *r.cells[2]},
                                  {"disabled", *r.cells[3] == "1"},
                                  {"quota_bytes", std::stoll(*r.cells[4])},
                                  {"used_bytes", std::stoll(*r.cells[5])},
                                  {"created_at", *r.cells[6]},
                                  {"approved", *r.cells[7] == "1"}};
                item["deleted_at"] =
                    r.cells[8].has_value() ? json::value{*r.cells[8]} : json::value{};
                item["has_vault"] = *r.cells[9] == "1";
                item["days_left"] =
                    r.cells[10].has_value() ? json::value{std::stoi(*r.cells[10])} : json::value{};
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
            const auto email = http::require_string(body, "email");
            const auto password = http::require_string(body, "password");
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
                    "INSERT INTO users (email, pass_hash, role, quota_bytes) "
                    "VALUES ($1, $2, $3, $4) "
                    "RETURNING id::text, email::text, role::text, disabled::int::text, "
                    "quota_bytes::text, used_bytes::text, created_at::text",
                    {email, hash, role, std::to_string(quota)});
            } catch (const db::error& err) {
                if (err.sqlstate() == "23505") {
                    co_return http::make_problem(http::status::conflict, "Email already exists");
                }
                throw;
            }
            const auto& r = res.rows[0].cells;
            co_await record_audit(actor, "admin.user.create", email,
                                  json::object{{"role", role}, {"quota_bytes", quota}});
            co_return http::make_json(http::status::created,
                                      json::object{{"id", *r[0]},
                                                   {"email", *r[1]},
                                                   {"role", *r[2]},
                                                   {"disabled", *r[3] == "1"},
                                                   {"quota_bytes", std::stoll(*r[4])},
                                                   {"used_bytes", std::stoll(*r[5])},
                                                   {"created_at", *r[6]}});
        });

    routes.add(http::verb::patch, "/api/v1/admin/users/{uid}",
               [&pool, require_admin, record_audit](
                   const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await require_admin(req);
                   const std::string uid = p.at("uid");
                   const auto body = http::require_object(req);
                   auto cur = co_await pool.query(
                       "SELECT email::text, role::text, disabled::int::text, quota_bytes::text, "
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
                   }
                   if (const auto* d = body.if_contains("disabled"); d != nullptr && d->is_bool()) {
                       disabled = d->as_bool();
                       if (disabled && uid == actor.id) {
                           co_return http::make_problem(http::status::bad_request,
                                                        "Cannot disable yourself");
                       }
                   }
                   if (const auto* q = body.if_contains("quota_bytes");
                       q != nullptr && q->is_int64()) {
                       quota = q->as_int64();
                   }
                   if (const auto* a = body.if_contains("approved"); a != nullptr && a->is_bool()) {
                       approved = a->as_bool();
                   }
                   auto updated = co_await pool.query(
                       "UPDATE users SET role = $2, disabled = $3, quota_bytes = $4, approved = $5 "
                       "WHERE id = $1::uuid "
                       "RETURNING id::text, email::text, role::text, disabled::int::text, "
                       "quota_bytes::text, used_bytes::text, created_at::text, approved::int::text",
                       {uid, role, disabled ? "true" : "false", std::to_string(quota),
                        approved ? "true" : "false"});
                   const auto& r = updated.rows[0].cells;
                   co_await record_audit(actor, "admin.user.update", *r[1],
                                         json::object{{"role", role},
                                                      {"disabled", disabled},
                                                      {"quota_bytes", quota},
                                                      {"approved", approved}});
                   co_return http::make_json(http::status::ok,
                                             json::object{{"id", *r[0]},
                                                          {"email", *r[1]},
                                                          {"role", *r[2]},
                                                          {"disabled", *r[3] == "1"},
                                                          {"quota_bytes", std::stoll(*r[4])},
                                                          {"used_bytes", std::stoll(*r[5])},
                                                          {"created_at", *r[6]},
                                                          {"approved", *r[7] == "1"}});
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
                "SELECT email::text, (deleted_at IS NOT NULL)::int::text, approved::int::text "
                "FROM users WHERE id = $1::uuid",
                {uid});
            if (cur.rows.empty()) {
                co_return http::make_problem(http::status::not_found, "User not found");
            }
            const std::string target_email = *cur.rows[0].cells[0];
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
                actor, "admin.user.delete", target_email,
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
                "RETURNING email::text",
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
                       "RETURNING (SELECT email::text FROM users WHERE id = $1::uuid)",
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
        return json::object{{"space_grace_days", s.space_grace_days},
                            {"user_grace_days", s.user_grace_days},
                            {"trash_grace_days", s.trash_grace_days},
                            {"registration_mode", s.registration_mode}};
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
            bool changed = false;
            if (const auto* days = body.if_contains("space_grace_days"); days != nullptr) {
                if (!days->is_int64() || days->as_int64() < 0 || days->as_int64() > 3650) {
                    co_return http::make_problem(http::status::bad_request, "Invalid setting",
                                                 "space_grace_days must be 0..3650");
                }
                co_await write_space_grace_days(pool, static_cast<int>(days->as_int64()));
                co_await record_audit(actor, "admin.settings.update", "space_grace_days",
                                      json::object{{"value", days->as_int64()}});
                changed = true;
            }
            if (const auto* udays = body.if_contains("user_grace_days"); udays != nullptr) {
                if (!udays->is_int64() || udays->as_int64() < 0 || udays->as_int64() > 3650) {
                    co_return http::make_problem(http::status::bad_request, "Invalid setting",
                                                 "user_grace_days must be 0..3650");
                }
                co_await write_user_grace_days(pool, static_cast<int>(udays->as_int64()));
                co_await record_audit(actor, "admin.settings.update", "user_grace_days",
                                      json::object{{"value", udays->as_int64()}});
                changed = true;
            }
            if (const auto* tdays = body.if_contains("trash_grace_days"); tdays != nullptr) {
                if (!tdays->is_int64() || tdays->as_int64() < 0 || tdays->as_int64() > 3650) {
                    co_return http::make_problem(http::status::bad_request, "Invalid setting",
                                                 "trash_grace_days must be 0..3650");
                }
                co_await write_trash_grace_days(pool, static_cast<int>(tdays->as_int64()));
                co_await record_audit(actor, "admin.settings.update", "trash_grace_days",
                                      json::object{{"value", tdays->as_int64()}});
                changed = true;
            }
            if (const auto* mode = body.if_contains("registration_mode"); mode != nullptr) {
                if (!mode->is_string() ||
                    (mode->as_string() != "public" && mode->as_string() != "approval")) {
                    co_return http::make_problem(
                        http::status::bad_request, "Invalid setting",
                        "registration_mode must be 'public' or 'approval'");
                }
                co_await write_registration_mode(pool, mode->as_string());
                co_await record_audit(actor, "admin.settings.update", "registration_mode",
                                      json::object{{"value", mode->as_string()}});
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
            const auto limit = std::min<std::int64_t>(query_int(req, "limit", 100), 500);
            auto rows = co_await pool.query(
                "SELECT id::text, actor_email, action, target, detail::text, created_at::text "
                "FROM audit_log ORDER BY id DESC LIMIT $1",
                {std::to_string(limit)});
            json::array out;
            for (const auto& r : rows.rows) {
                out.push_back(json::object{{"id", std::stoll(*r.cells[0])},
                                           {"actor_email", r.cells[1].value_or("")},
                                           {"action", *r.cells[2]},
                                           {"target", r.cells[3].value_or("")},
                                           {"detail", json::parse(r.cells[4].value_or("{}"))},
                                           {"created_at", *r.cells[5]}});
            }
            co_return http::make_json(http::status::ok, out);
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
