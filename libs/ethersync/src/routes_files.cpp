#include "routes_detail.hpp"

#include <boost/json.hpp>
#include <boost/url.hpp>
#include <cctype>
#include <chrono>
#include <memory>
#include <optional>
#include <string>

#include <spdlog/spdlog.h>

#include <ether/auth/http.hpp>
#include <ether/auth/password.hpp>
#include <ether/content/hash.hpp>
#include <ether/http/json.hpp>
#include <ether/http/problem.hpp>
#include <ether/http/rate_limit.hpp>
#include <ether/image/image.hpp>
#include <ether/sync/repo.hpp>
#include <ether/sync/scraper.hpp>

#include "repo_shared.hpp"

namespace ether::sync {

namespace {

// Every share route that can reach the argon2 password check — the GETs
// included — must pass the limiter first, or the check is an unauthenticated
// CPU burner and an unlimited guessing oracle.
void throttle_share(http::rate_limiter& limiter, const request& req, const params& p,
                    const char* kind) {
    const std::string remote =
        req["X-Ether-Remote-Addr"].empty() ? "-" : std::string{req["X-Ether-Remote-Addr"]};
    if (!limiter.allow(std::string{kind} + "-ip:" + remote, 60, std::chrono::seconds{60}) ||
        !limiter.allow(std::string{kind} + "-token:" + std::string{p.at("token")}, 60,
                       std::chrono::seconds{60})) {
        throw http::http_error{http::status::too_many_requests, "Too many attempts",
                               "share throttled; retry in a minute"};
    }
}

std::optional<std::string> share_password_header(const request& req) {
    const auto header = req["X-Share-Password"];
    if (header.empty()) {
        return std::nullopt;
    }
    if (header.size() > 1024) {
        throw http::http_error{http::status::bad_request, "Invalid password",
                               "password exceeds the length limit"};
    }
    return std::string{header};
}

} // namespace

void wire_files_routes(http::router& routes, db::pool& pool, store::store& storage) {
    // Share-password guesses cost a full argon2 verify; cap them per source
    // address and per link — this path is unauthenticated.
    const auto share_limiter = std::make_shared<http::rate_limiter>();
    // Chunk ingest and the exists-probe cost server work per request; per-user
    // budgets, wide enough for bulk sync (512 hashes at 60/min = 30k hashes/min).
    const auto chunk_limiter = std::make_shared<http::rate_limiter>();
    constexpr auto kShareWindow = std::chrono::seconds{60};
    constexpr auto kChunkWindow = std::chrono::seconds{60};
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
            // A live-name collision is a conflict the client can adopt around,
            // not a server fault — map the unique violation to 409 instead of
            // letting it surface as a 500 "handler failed".
            try {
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
                const auto result = co_await commit(pool, actor, p.at("sid"), commit_req);
                co_await index_photo_meta(pool, storage, actor, p.at("sid"), result.node);
                co_await index_audio_meta(pool, storage, actor, p.at("sid"), result.node);
                co_return http::make_json(
                    http::status::created,
                    json::object{{"node", node_json(result.node)},
                                 {"version_id", result.version_id},
                                 {"conflict_copied", result.conflict_copied}});
            } catch (const db::error& err) {
                if (err.sqlstate() == "23505") {
                    throw http::http_error{http::status::conflict, "Name already exists",
                                           "a live node with this name already exists here"};
                }
                throw;
            }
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
                           json::array tags;
                           for (const auto& tag : meta->second.tags) {
                               tags.push_back(json::string{tag});
                           }
                           m["tags"] = std::move(tags);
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

    // Bulk trash operations: {"ids": [...]} (max 500). Each id runs the same
    // checks as its single-item route; failures ride the reply per id rather
    // than aborting the batch.
    const auto bulk_ids = [](const request& req) {
        const auto body = http::require_object(req);
        const auto* ids = body.if_contains("ids");
        if (ids == nullptr || !ids->is_array() || ids->as_array().empty() ||
            ids->as_array().size() > 500) {
            throw http::http_error{http::status::bad_request, "Invalid request",
                                   "ids must hold 1..500 node ids"};
        }
        std::vector<std::string> out;
        for (const auto& id : ids->as_array()) {
            if (!id.is_string()) {
                throw http::http_error{http::status::bad_request, "Invalid request",
                                       "ids must be strings"};
            }
            out.push_back(std::string{id.as_string()});
        }
        return out;
    };
    const auto bulk_json = [](const bulk_trash_result& result, const char* ok_key) {
        json::array failed;
        for (const auto& failure : result.failed) {
            failed.push_back(json::object{{"id", failure.id}, {"reason", failure.reason}});
        }
        return http::make_json(http::status::ok,
                               json::object{{ok_key, result.ok}, {"failed", std::move(failed)}});
    };
    routes.add(http::verb::post, "/api/v1/trash/purge",
               [&pool, &storage, bulk_ids,
                bulk_json](const request& req, const params&) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto ids = bulk_ids(req);
                   co_return bulk_json(co_await purge_trashed_bulk(pool, storage, actor, ids),
                                       "purged");
               });
    routes.add(http::verb::post, "/api/v1/trash/restore",
               [&pool, bulk_ids, bulk_json](const request& req,
                                            const params&) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto ids = bulk_ids(req);
                   co_return bulk_json(co_await restore_trashed_bulk(pool, actor, ids), "restored");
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
            if (!body.contains("name") && !body.contains("parent_id")) {
                co_return http::make_problem(http::status::bad_request, "Nothing to change",
                                             "provide name and/or parent_id");
            }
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
            const auto result = co_await commit(pool, actor, "", commit_req);
            co_await index_photo_meta(pool, storage, actor, result.node.space_id, result.node);
            co_await index_audio_meta(pool, storage, actor, result.node.space_id, result.node);
            co_return http::make_json(http::status::created,
                                      json::object{{"node", node_json(result.node)},
                                                   {"version_id", result.version_id},
                                                   {"conflict_copied", result.conflict_copied}});
        });

    // Gallery tags: a photo's whole list replaces on PUT (editors); the
    // distinct-with-counts list feeds the grid's filter chips (viewers).
    routes.add(
        http::verb::put, "/api/v1/nodes/{nid}/photo-tags",
        [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            const auto body = http::require_object(req);
            const auto* tags = body.if_contains("tags");
            std::vector<std::string> list;
            if (tags != nullptr && tags->is_array()) {
                for (const auto& tag : tags->as_array()) {
                    if (!tag.is_string()) {
                        co_return http::make_problem(http::status::bad_request, "Invalid tag",
                                                     "tags must be strings");
                    }
                    list.push_back(std::string{tag.as_string()});
                }
            }
            const auto stored = co_await set_photo_tags(pool, actor, p.at("nid"), std::move(list));
            json::array out;
            for (const auto& tag : stored) {
                out.push_back(json::string{tag});
            }
            co_return http::make_json(http::status::ok, json::object{{"tags", std::move(out)}});
        });

    routes.add(http::verb::get, "/api/v1/spaces/{sid}/photo-tags",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto counts = co_await list_photo_tags(pool, actor, p.at("sid"));
                   json::array out;
                   for (const auto& count : counts) {
                       out.push_back(json::object{{"tag", json::string{count.tag}},
                                                  {"count", json::value{count.count}}});
                   }
                   co_return http::make_json(http::status::ok,
                                             json::object{{"tags", std::move(out)}});
               });

    routes.add(http::verb::post, "/api/v1/spaces/{sid}/photo-tags/rename",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   const auto affected = co_await rename_photo_tag(
                       pool, actor, p.at("sid"), http::require_string(body, "from"),
                       http::require_string(body, "to"));
                   co_return http::make_json(http::status::ok, json::object{{"renamed", affected}});
               });

    routes.add(http::verb::post, "/api/v1/spaces/{sid}/photo-tags/delete",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto body = http::require_object(req);
                   const auto affected = co_await delete_photo_tag(
                       pool, actor, p.at("sid"), http::require_string(body, "tag"));
                   co_return http::make_json(http::status::ok, json::object{{"deleted", affected}});
               });

    // Server-side photo edit: rotate in quarter-turns and/or crop, committed
    // as a new version exactly like the WOPI PutFile path. The re-encode
    // carries no EXIF, so capture metadata must survive via a dims-only
    // photo-meta update instead of the usual commit-time re-index.
    routes.add(
        http::verb::post, "/api/v1/nodes/{nid}/transform",
        [&pool, &storage](const request& req, const params& p) -> http::net::awaitable<response> {
            constexpr std::int64_t kMaxEditSourceBytes = 32 * 1024 * 1024;
            const auto actor = co_await auth::require_user(pool, req);
            const node_info node = co_await get_node(pool, actor, p.at("nid"));
            if (node.is_dir || !node.current_version_id.has_value()) {
                co_return http::make_problem(http::status::bad_request, "Not an editable image",
                                             "the node has no file content");
            }
            if (node.size > kMaxEditSourceBytes) {
                co_return http::make_problem(http::status::payload_too_large,
                                             "Image too large to edit");
            }
            const std::string lower = [&name = node.name] {
                std::string out{name};
                for (char& c : out) {
                    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                }
                return out;
            }();
            if (!lower.ends_with(".jpg") && !lower.ends_with(".jpeg") && !lower.ends_with(".png") &&
                !lower.ends_with(".webp")) {
                co_return http::make_problem(http::status::unsupported_media_type,
                                             "Only JPEG, PNG and WebP photos can be edited");
            }
            if ((co_await role_on_node(pool, actor, node)) < access_role::editor) {
                co_return http::make_problem(http::status::forbidden, "Forbidden",
                                             "editor access required");
            }

            const auto body = http::require_object(req);
            int turns = 0;
            if (const auto* rotate = body.if_contains("rotate"); rotate != nullptr) {
                if (!rotate->is_int64()) {
                    co_return http::make_problem(http::status::bad_request, "Invalid rotate",
                                                 "rotate must be an integer");
                }
                const auto degrees = rotate->get_int64();
                if (degrees != 0 && degrees != 90 && degrees != 180 && degrees != 270) {
                    co_return http::make_problem(http::status::bad_request, "Invalid rotate",
                                                 "rotate must be 0, 90, 180 or 270");
                }
                turns = static_cast<int>(degrees / 90);
            }
            std::optional<image::crop_rect> crop;
            if (const auto* rect = body.if_contains("crop"); rect != nullptr) {
                if (!rect->is_object()) {
                    co_return http::make_problem(http::status::bad_request, "Invalid crop",
                                                 "crop must be {x, y, w, h}");
                }
                const auto& fields = rect->as_object();
                std::int64_t values[4] = {0, 0, 0, 0};
                const char* names[4] = {"x", "y", "w", "h"};
                for (int i = 0; i < 4; ++i) {
                    const auto* value = fields.if_contains(names[i]);
                    if (value == nullptr || !value->is_int64()) {
                        co_return http::make_problem(http::status::bad_request, "Invalid crop",
                                                     std::string{"crop."} + names[i] +
                                                         " must be an integer");
                    }
                    values[i] = value->get_int64();
                }
                if (values[0] < 0 || values[1] < 0 || values[2] < 1 || values[3] < 1) {
                    co_return http::make_problem(http::status::bad_request, "Invalid crop",
                                                 "crop must be inside the image");
                }
                crop = image::crop_rect{static_cast<int>(values[0]), static_cast<int>(values[1]),
                                        static_cast<int>(values[2]), static_cast<int>(values[3])};
            }

            const auto content = co_await node_content(pool, storage, actor, node.id);
            const auto edited = image::edit_image(content, turns, crop);
            if (!edited.has_value()) {
                co_return http::make_problem(
                    http::status::bad_request, "Not an editable image",
                    "the file did not decode as a JPEG, PNG or WebP image");
            }
            const auto hash = co_await storage.ingest_plain(edited->bytes);
            // The server put these bytes on the actor's behalf; commit's
            // possession gate still needs them staged as theirs.
            co_await record_chunk_uploads(pool, actor.id, {hash});
            commit_request commit_req;
            commit_req.node_id = node.id;
            commit_req.chunks.push_back(
                manifest_chunk{.hash_hex = hash, .size = edited->bytes.size(), .offset = 0});
            commit_req.size = edited->bytes.size();
            const auto result = co_await commit(pool, actor, "", commit_req);
            // The version is already committed — a metadata hiccup must not
            // report the edit as failed.
            try {
                co_await update_photo_meta_dims(pool, node.id, node.space_id, edited->width,
                                                edited->height);
            } catch (const std::exception& err) {
                spdlog::warn("photo dims update failed for {}: {}", node.name, err.what());
            }
            co_return http::make_json(
                http::status::created,
                json::object{{"node", node_json(result.node)}, {"version_id", result.version_id}});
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

    // Chunk hash list of the current version — the cross-federation relay
    // walks these and re-serves each chunk from the origin's chunk endpoint.
    routes.add(http::verb::get, "/api/v1/nodes/{nid}/hashes",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto node = co_await fetch_node(pool, p.at("nid"));
                   if ((co_await role_on_node(pool, actor, node)) < access_role::viewer) {
                       throw http::http_error{http::status::forbidden, "Forbidden"};
                   }
                   json::array hashes;
                   for (const auto& hash : co_await content_hashes(pool, node)) {
                       hashes.push_back(boost::json::string{hash});
                   }
                   co_return http::make_json(http::status::ok,
                                             json::object{{"hashes", std::move(hashes)}});
               });

    routes.add(
        http::verb::get, "/api/v1/nodes/{nid}/content",
        [&pool, &storage](const request& req, const params& p) -> http::net::awaitable<response> {
            // Media elements cannot send headers; the token rides in the query.
            std::optional<std::string> bearer = auth::bearer_token(req);
            if (!bearer.has_value()) {
                bearer = query_param(req, "token");
            }
            const auto actor = co_await auth::resolve_session(pool, bearer.value_or(""));
            if (!actor.has_value()) {
                co_return http::make_problem(http::status::unauthorized, "Missing bearer token");
            }
            const node_info node = co_await get_node(pool, *actor, p.at("nid"));
            // Media elements refuse to play unknown types; map common ones.
            const bool forced = query_param(req, "download").value_or("") == "1";
            co_return co_await streamed_content_ranged(pool, storage, node, content_mime(node.name),
                                                       req, forced ? node.name : "");
        });

    routes.add(http::verb::post, "/api/v1/chunks",
               [&pool, &storage, chunk_limiter,
                kChunkWindow](const request& req, const params&) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   if (!chunk_limiter->allow("chunk-ingest:" + actor.id, 120, kChunkWindow)) {
                       co_return http::make_problem(http::status::too_many_requests,
                                                    "Too many uploads",
                                                    "chunk ingest throttled; retry in a minute");
                   }
                   const auto hash = req["X-Ether-Blake3"];
                   if (hash.empty()) {
                       // browser path: server hashes plaintext and reports it back
                       const auto hex = co_await storage.ingest_plain(
                           store::as_bytes(std::string_view{req.body().data(), req.body().size()}));
                       co_await record_chunk_uploads(pool, actor.id, {hex});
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
                   co_await record_chunk_uploads(pool, actor.id, {std::string{hash}});
                   response res{http::status::no_content, 11};
                   res.prepare_payload();
                   co_return res;
               });

    routes.add(
        http::verb::post, "/api/v1/chunks/exists",
        [&pool, &storage, chunk_limiter,
         kChunkWindow](const request& req, const params&) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            // The probe answers for any store-held hash; uncapped it is a cheap
            // global oracle — the per-user budget gates bulk sync use instead.
            if (!chunk_limiter->allow("chunk-exists:" + actor.id, 60, kChunkWindow)) {
                co_return http::make_problem(http::status::too_many_requests, "Too many probes",
                                             "chunk probe throttled; retry in a minute");
            }
            const auto body = http::require_object(req);
            const auto* hashes = body.if_contains("hashes");
            if (hashes == nullptr || !hashes->is_array()) {
                throw http::http_error{http::status::bad_request, "hashes must be an array"};
            }
            if (hashes->as_array().size() > 512) {
                throw http::http_error{http::status::bad_request, "at most 512 hashes per probe"};
            }
            std::vector<std::string> wanted;
            wanted.reserve(hashes->as_array().size());
            for (const auto& entry : hashes->as_array()) {
                if (!entry.is_string()) {
                    throw http::http_error{http::status::bad_request, "hash must be a string"};
                }
                const std::string hex{entry.as_string()};
                // Lowercase hex only: the store's hash compares and probe
                // responses are lowercase, and a case-blind accept would
                // report an uppercase hash as permanently "missing".
                if (hex.size() != 64 || !std::all_of(hex.begin(), hex.end(), [](unsigned char c) {
                        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
                    })) {
                    throw http::http_error{http::status::bad_request, "invalid chunk hash"};
                }
                wanted.push_back(hex);
            }
            const auto missing = co_await storage.missing_hashes(wanted);
            json::array out;
            for (const auto& hex : missing) {
                out.emplace_back(hex);
            }
            co_return http::make_json(http::status::ok, json::object{{"missing", std::move(out)}});
        });

    // Bulk ingest: length-prefixed items of u32_le compressed_len | 32 raw
    // hash bytes | compressed payload. One request carries up to 64 chunks;
    // the server verifies every hash, stores objects, and commits all rows
    // in one transaction — the fsync-bound disk pays once per batch.
    routes.add(
        http::verb::post, "/api/v1/chunks/batch",
        [&pool, &storage, chunk_limiter,
         kChunkWindow](const request& req, const params&) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            // Same budget as the single-chunk ingest: one batch request is
            // one request for the limiter, whatever it carries.
            if (!chunk_limiter->allow("chunk-ingest:" + actor.id, 120, kChunkWindow)) {
                co_return http::make_problem(http::status::too_many_requests, "Too many uploads",
                                             "chunk ingest throttled; retry in a minute");
            }
            const std::string_view raw{req.body().data(), req.body().size()};
            const auto read_u32_le = [&raw](std::size_t at) {
                return static_cast<std::uint32_t>(static_cast<unsigned char>(raw[at])) |
                       (static_cast<std::uint32_t>(static_cast<unsigned char>(raw[at + 1])) << 8) |
                       (static_cast<std::uint32_t>(static_cast<unsigned char>(raw[at + 2])) << 16) |
                       (static_cast<std::uint32_t>(static_cast<unsigned char>(raw[at + 3])) << 24);
            };
            std::vector<std::pair<std::string, std::vector<std::byte>>> items;
            std::vector<std::string> batch_hashes;
            std::size_t pos = 0;
            while (pos < raw.size()) {
                if (raw.size() - pos < 36) {
                    throw http::http_error{http::status::bad_request, "truncated chunk batch"};
                }
                const std::uint32_t clen = read_u32_le(pos);
                pos += 4;
                // Math in 64 bits: 32 + clen would wrap in uint32, so a tiny
                // body with a huge clen could pass this check and then build
                // a multi-gigabyte vector from an out-of-bounds pointer.
                const std::uint64_t need = 32ull + clen;
                if (clen == 0 || raw.size() - pos < need) {
                    throw http::http_error{http::status::bad_request, "truncated chunk batch"};
                }
                const auto hash_bytes_ptr = reinterpret_cast<const std::byte*>(raw.data() + pos);
                std::string hex = store::to_hex(
                    std::span<const std::byte>{hash_bytes_ptr, static_cast<std::size_t>(32)});
                pos += 32;
                const auto payload_ptr = reinterpret_cast<const std::byte*>(raw.data() + pos);
                batch_hashes.push_back(hex);
                items.emplace_back(std::move(hex),
                                   std::vector<std::byte>{
                                       payload_ptr, payload_ptr + static_cast<std::size_t>(clen)});
                pos += clen;
                if (items.size() > 64) {
                    throw http::http_error{http::status::bad_request,
                                           "at most 64 chunks per batch"};
                }
            }
            try {
                co_await storage.ingest_batch(std::move(items));
            } catch (const std::runtime_error& err) {
                throw http::http_error{http::status::unprocessable_entity,
                                       "Chunk verification failed", err.what()};
            }
            // items moved; the hashes were collected before the ingest so
            // every verified chunk lands in the caller's possession record.
            co_await record_chunk_uploads(pool, actor.id, batch_hashes);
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
               [&pool, share_limiter](const request& req,
                                      const params& p) -> http::net::awaitable<response> {
                   throttle_share(*share_limiter, req, p, "share-view");
                   const auto password = share_password_header(req);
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

    routes.add(
        http::verb::post, "/api/v1/share/{token}/unlock",
        [&pool, share_limiter, kShareWindow](const request& req,
                                             const params& p) -> http::net::awaitable<response> {
            const auto body = http::require_object(req);
            const auto password = http::require_string(body, "password");
            if (password.size() > 1024) {
                throw http::http_error{http::status::bad_request, "Invalid password",
                                       "password exceeds the length limit"};
            }
            const std::string remote =
                req["X-Ether-Remote-Addr"].empty() ? "-" : std::string{req["X-Ether-Remote-Addr"]};
            const bool allowed =
                share_limiter->allow("share-ip:" + remote, 10, kShareWindow) &&
                share_limiter->allow("share-token:" + std::string{p.at("token")}, 10, kShareWindow);
            if (!allowed) {
                throw http::http_error{http::status::too_many_requests, "Too many attempts",
                                       "share unlock throttled; retry in a minute"};
            }
            const auto view = co_await unlock_share(pool, p.at("token"), password);
            co_return http::make_json(http::status::ok, json::object{{"node", node_json(view.node)},
                                                                     {"perms", view.share.perms},
                                                                     {"locked", false}});
        });

    routes.add(http::verb::get, "/api/v1/share/{token}/nodes",
               [&pool, share_limiter](const request& req,
                                      const params& p) -> http::net::awaitable<response> {
                   throttle_share(*share_limiter, req, p, "share-view");
                   std::optional<std::string> parent;
                   if (const auto value = query_param(req, "parent_id")) {
                       if (*value != "root") {
                           parent = *value;
                       }
                   }
                   const auto password = share_password_header(req);
                   json::array children;
                   for (const auto& node :
                        co_await share_children(pool, p.at("token"), parent, password)) {
                       children.push_back(node_json(node));
                   }
                   co_return http::make_json(http::status::ok, children);
               });

    routes.add(http::verb::get, "/api/v1/share/{token}/nodes/{nid}/content",
               [&pool, &storage, share_limiter](const request& req,
                                                const params& p) -> http::net::awaitable<response> {
                   throttle_share(*share_limiter, req, p, "share-view");
                   const auto password = share_password_header(req);
                   const node_info node =
                       co_await share_node(pool, p.at("token"), p.at("nid"), password);
                   const bool forced = query_param(req, "download").value_or("") == "1";
                   co_return co_await streamed_content_ranged(
                       pool, storage, node, content_mime(node.name), req, forced ? node.name : "");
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

    routes.add(http::verb::get, "/api/v1/search",
               [&pool](const request& req, const params&) -> http::net::awaitable<response> {
                   const auto actor = co_await auth::require_user(pool, req);
                   const auto query = query_param(req, "q").value_or("");
                   json::array results;
                   for (const auto& hit : co_await search_all_nodes(pool, actor, query)) {
                       json::object row = json::value_to<json::object>(node_json(hit.node));
                       row.emplace("space_name", hit.space_name);
                       row.emplace("space_kind", hit.space_kind);
                       results.push_back(row);
                   }
                   co_return http::make_json(http::status::ok, results);
               });

} // wire_files_routes

} // namespace ether::sync
