#include <boost/asio.hpp>
#include <boost/beast.hpp>
#include <boost/json.hpp>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <filesystem>
#include <thread>

#include <ether/api/api.hpp>
#include <ether/db/migrations.hpp>
#include <ether/http/server.hpp>
#include <ether/store/store.hpp>
#include <ether/sync/routes.hpp>

#include "support.hpp"

namespace db = ether::db;

namespace {

namespace beast = boost::beast;
namespace http = beast::http;
namespace net = boost::asio;

// Shared e2e helpers (support.hpp) live in ether::test.
using ether::test::body_request;
using ether::test::body_response;
using ether::test::send;
using ether::test::temp_dir;
namespace json = boost::json;

using body_request = http::request<http::string_body>;
using body_response = http::response<http::string_body>;

struct settings_stack {
    ether::http::registry metrics;
    ether::http::router api;
    ether::http::ws_hub hub;
    ether::store::store storage;
    net::io_context io;
    std::unique_ptr<ether::http::server> server;
    std::thread runner;
    std::string port;

    settings_stack(db::pool& pool, const std::filesystem::path& store_root)
        : storage(ether::store::storage_params{.root = store_root,
                                               .zstd_level = 3,
                                               .encryption = true,
                                               .chunking = {64 * 1024, 128 * 1024, 512 * 1024}},
                  pool) {
        ether::test::run(storage.open());
        etherd::wire_api_routes(api, pool, {.time_cost = 1, .memory_kib = 8192, .parallelism = 1});
        ether::sync::wire_sync_routes(api, pool, storage);
        ether::http::ws_config events_ws = ether::sync::make_ws_config(pool);
        server = std::make_unique<ether::http::server>(
            io, ether::http::server::endpoint{"127.0.0.1", 0}, api, metrics, std::nullopt, &hub,
            &events_ws, 9 * 1024 * 1024);
        port = std::to_string(server->port());
        server->start();
        runner = std::thread{[this] { io.run(); }};
    }

    ~settings_stack() {
        server->stop();
        io.stop();
        if (runner.joinable()) {
            runner.join();
        }
    }
};

std::string login_token(const std::string& port, const std::string& username,
                        const std::string& password) {
    const auto res =
        send(port, http::verb::post, "/api/v1/auth/login", "",
             json::serialize(json::object{{"username", username}, {"password", password}}));
    if (res.result_int() != 200) {
        return {};
    }
    return std::string{json::parse(res.body()).as_object().at("token").as_string()};
}

} // namespace

TEST_CASE("user settings: password change and recoverable space deletion") {
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.migrate(db::embedded_migrations()));
    ether::test::run(pool.exec("TRUNCATE chunks, users, spaces, nodes, versions, journal, "
                               "chunk_refs, shares, grants, groups, group_members, "
                               "board_posts, photo_meta, photo_thumbnails, audit_log, "
                               "settings CASCADE"));
    ether::test::run(
        pool.exec("INSERT INTO settings (key, value) VALUES ('space_grace_days', '30'::jsonb)"));
    temp_dir store{"ether-settings-"};
    settings_stack s{pool, store.path};

    REQUIRE(send(s.port, http::verb::post, "/api/v1/auth/register", "",
                 json::serialize(json::object{{"username", "sam"}, {"password", "first password"}}))
                .result_int() == 201);
    std::string token = login_token(s.port, "sam", "first password");
    REQUIRE(!token.empty());

    // A second session that must die when the password changes.
    const std::string other_token = login_token(s.port, "sam", "first password");
    REQUIRE(!other_token.empty());

    SECTION("password change: gates on the current password, revokes other sessions") {
        // Wrong current password is rejected.
        CHECK(send(s.port, http::verb::post, "/api/v1/auth/password", token,
                   json::serialize(
                       json::object{{"current", "wrong password"}, {"next", "second password"}}))
                  .result_int() == 401);
        // Too-short next password is rejected.
        CHECK(send(s.port, http::verb::post, "/api/v1/auth/password", token,
                   json::serialize(json::object{{"current", "first password"}, {"next", "short"}}))
                  .result_int() == 400);

        REQUIRE(send(s.port, http::verb::post, "/api/v1/auth/password", token,
                     json::serialize(
                         json::object{{"current", "first password"}, {"next", "second password"}}))
                    .result_int() == 204);

        // The current session survives; the other session is revoked.
        CHECK(send(s.port, http::verb::get, "/api/v1/me", token).result_int() == 200);
        CHECK(send(s.port, http::verb::get, "/api/v1/me", other_token).result_int() == 401);
        // Old password no longer logs in; the new one does.
        CHECK(login_token(s.port, "sam", "first password").empty());
        token = login_token(s.port, "sam", "second password");
        REQUIRE(!token.empty());
    }

    SECTION("space deletion hides the space, restore brings it back") {
        const auto created = send(s.port, http::verb::post, "/api/v1/spaces", token,
                                  json::serialize(json::object{{"name", "Keepme"}}));
        REQUIRE(created.result_int() == 201);
        const std::string sid =
            std::string{json::parse(created.body()).as_object().at("id").as_string()};

        REQUIRE(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/nodes", token,
                     json::serialize(json::object{{"name", "d"}, {"kind", "dir"}}))
                    .result_int() == 201);

        // Delete: 204, then hidden from lists and access is denied.
        REQUIRE(send(s.port, http::verb::delete_, "/api/v1/spaces/" + sid, token).result_int() ==
                204);
        CHECK(send(s.port, http::verb::delete_, "/api/v1/spaces/" + sid, token).result_int() ==
              409); // already deleted
        const auto listed = send(s.port, http::verb::get, "/api/v1/spaces", token);
        CHECK(json::parse(listed.body()).as_array().empty());
        CHECK(send(s.port, http::verb::get, "/api/v1/spaces/" + sid, token).result_int() == 404);
        CHECK(
            send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/nodes?parent_id=root", token)
                .result_int() == 403);

        // The deleted-spaces listing shows it with the grace countdown.
        const auto deleted = send(s.port, http::verb::get, "/api/v1/deleted-spaces", token);
        REQUIRE(deleted.result_int() == 200);
        const auto rows = json::parse(deleted.body()).as_array();
        REQUIRE(rows.size() == 1);
        CHECK(rows.at(0).as_object().at("name").as_string() == "Keepme");
        CHECK(rows.at(0).as_object().at("days_left").as_int64() >= 29);

        // Restore: the space and its tree come back.
        REQUIRE(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/restore", token)
                    .result_int() == 204);
        const auto back = send(s.port, http::verb::get, "/api/v1/spaces", token);
        REQUIRE(json::parse(back.body()).as_array().size() == 1);
        CHECK(
            send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/nodes?parent_id=root", token)
                .result_int() == 200);
        CHECK(send(s.port, http::verb::get, "/api/v1/deleted-spaces", token).body() == "[]");
    }

    SECTION("purge=1 force-deletes only spaces inside the grace window") {
        const auto created = send(s.port, http::verb::post, "/api/v1/spaces", token,
                                  json::serialize(json::object{{"name", "Nowgone"}}));
        REQUIRE(created.result_int() == 201);
        const std::string sid =
            std::string{json::parse(created.body()).as_object().at("id").as_string()};

        // Force delete on a live space is refused: delete first.
        CHECK(send(s.port, http::verb::delete_, "/api/v1/spaces/" + sid + "?purge=1", token)
                  .result_int() == 409);

        // Soft delete, then force delete from the recovery list.
        REQUIRE(send(s.port, http::verb::delete_, "/api/v1/spaces/" + sid, token).result_int() ==
                204);
        CHECK(send(s.port, http::verb::get, "/api/v1/deleted-spaces", token).body() != "[]");
        REQUIRE(send(s.port, http::verb::delete_, "/api/v1/spaces/" + sid + "?purge=1", token)
                    .result_int() == 204);
        CHECK(send(s.port, http::verb::get, "/api/v1/spaces", token).body() == "[]");
        CHECK(send(s.port, http::verb::get, "/api/v1/deleted-spaces", token).body() == "[]");
        CHECK(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/restore", token)
                  .result_int() == 404);
    }

    SECTION("admin grace setting drives purge") {
        const auto created = send(s.port, http::verb::post, "/api/v1/spaces", token,
                                  json::serialize(json::object{{"name", "Goner"}}));
        const std::string sid =
            std::string{json::parse(created.body()).as_object().at("id").as_string()};
        REQUIRE(send(s.port, http::verb::delete_, "/api/v1/spaces/" + sid, token).result_int() ==
                204);

        // Promote to admin; read + narrow the grace window.
        ether::test::run(pool.exec("UPDATE users SET role = 'admin' WHERE username = 'sam'"));
        const auto settings = send(s.port, http::verb::get, "/api/v1/admin/settings", token);
        REQUIRE(settings.result_int() == 200);
        CHECK(json::parse(settings.body()).as_object().at("space_grace_days").as_int64() == 30);

        REQUIRE(send(s.port, http::verb::patch, "/api/v1/admin/settings", token,
                     json::serialize(json::object{{"space_grace_days", 0}}))
                    .result_int() == 200);
        // Out-of-range values are rejected.
        CHECK(send(s.port, http::verb::patch, "/api/v1/admin/settings", token,
                   json::serialize(json::object{{"space_grace_days", 9999}}))
                  .result_int() == 400);

        // With a zero-day window the space is gone from recovery and purged.
        CHECK(send(s.port, http::verb::get, "/api/v1/deleted-spaces", token).body() == "[]");
        const auto gc = send(s.port, http::verb::post, "/api/v1/admin/gc", token, "{}");
        REQUIRE(gc.result_int() == 200);
        CHECK(json::parse(gc.body()).as_object().at("spaces_purged").as_int64() == 1);
        auto gone = ether::test::run(pool.query("SELECT 1 FROM spaces WHERE id = $1::uuid", {sid}));
        CHECK(gone.rows.empty());

        // Restore the default for the next section run.
        ether::test::run(
            pool.exec("UPDATE settings SET value = '30'::jsonb WHERE key = 'space_grace_days'"));
    }

    SECTION("admin settings save audits only real changes") {
        ether::test::run(pool.exec("UPDATE users SET role = 'admin' WHERE username = 'sam'"));
        const auto audit_rows = [&pool](const std::string& target) {
            return ether::test::run(
                pool.query("SELECT count(*) FROM audit_log WHERE action = 'admin.settings.update' "
                           "AND target = $1",
                           {target}));
        };

        // First save of a value: written and audited exactly once.
        REQUIRE(send(s.port, http::verb::patch, "/api/v1/admin/settings", token,
                     json::serialize(json::object{{"feed_poll_minutes", 90}}))
                    .result_int() == 200);
        CHECK(std::stoll(*audit_rows("feed_poll_minutes").rows[0].cells[0]) == 1);

        // Resaving today's value changes nothing: no new audit entry.
        REQUIRE(send(s.port, http::verb::patch, "/api/v1/admin/settings", token,
                     json::serialize(json::object{{"feed_poll_minutes", 90}}))
                    .result_int() == 200);
        CHECK(std::stoll(*audit_rows("feed_poll_minutes").rows[0].cells[0]) == 1);

        // A real diff audits again.
        REQUIRE(send(s.port, http::verb::patch, "/api/v1/admin/settings", token,
                     json::serialize(json::object{{"feed_poll_minutes", 60}}))
                    .result_int() == 200);
        CHECK(std::stoll(*audit_rows("feed_poll_minutes").rows[0].cells[0]) == 2);
    }

    SECTION("trash retention purges expired nodes") {
        const auto created = send(s.port, http::verb::post, "/api/v1/spaces", token,
                                  json::serialize(json::object{{"name", "Bin"}}));
        REQUIRE(created.result_int() == 201);
        const std::string sid =
            std::string{json::parse(created.body()).as_object().at("id").as_string()};
        const auto folder =
            send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/nodes", token,
                 json::serialize(json::object{{"name", "junk"}, {"kind", "dir"}}));
        REQUIRE(folder.result_int() == 201);
        std::string nid = std::string{json::parse(folder.body()).as_object().at("id").as_string()};
        REQUIRE(send(s.port, http::verb::delete_, "/api/v1/nodes/" + nid, token).result_int() ==
                204);

        // Promote to admin; defaults expose the trash retention setting.
        ether::test::run(pool.exec("UPDATE users SET role = 'admin' WHERE username = 'sam'"));
        const auto settings = send(s.port, http::verb::get, "/api/v1/admin/settings", token);
        REQUIRE(settings.result_int() == 200);
        CHECK(json::parse(settings.body()).as_object().at("trash_grace_days").as_int64() == 30);
        CHECK(json::parse(settings.body()).as_object().at("feed_poll_minutes").as_int64() == 30);
        CHECK(json::parse(settings.body()).as_object().at("mb_contact").as_string() == "");
        CHECK(send(s.port, http::verb::patch, "/api/v1/admin/settings", token,
                   json::serialize(json::object{{"trash_grace_days", 9999}}))
                  .result_int() == 400);
        // The MusicBrainz contact rides the settings like everything else.
        CHECK(send(s.port, http::verb::patch, "/api/v1/admin/settings", token,
                   json::serialize(json::object{{"mb_contact", "https://example.org/contact"}}))
                  .result_int() == 200);
        CHECK(json::parse(send(s.port, http::verb::get, "/api/v1/admin/settings", token).body())
                  .as_object()
                  .at("mb_contact")
                  .as_string() == "https://example.org/contact");
        // The feed poll interval clamps to 5..1440 like the day-based knobs.
        CHECK(send(s.port, http::verb::patch, "/api/v1/admin/settings", token,
                   json::serialize(json::object{{"feed_poll_minutes", 1}}))
                  .result_int() == 400);
        CHECK(send(s.port, http::verb::patch, "/api/v1/admin/settings", token,
                   json::serialize(json::object{{"feed_poll_minutes", 90}}))
                  .result_int() == 200);

        // purge=1 refuses live nodes but deletes trashed ones outright.
        const auto live = send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/nodes", token,
                               json::serialize(json::object{{"name", "live"}, {"kind", "dir"}}));
        const std::string live_id =
            std::string{json::parse(live.body()).as_object().at("id").as_string()};
        CHECK(send(s.port, http::verb::delete_, "/api/v1/nodes/" + live_id + "?purge=1", token)
                  .result_int() == 409);
        CHECK(send(s.port, http::verb::delete_, "/api/v1/nodes/" + nid + "?purge=1", token)
                  .result_int() == 204);
        CHECK(send(s.port, http::verb::get, "/api/v1/nodes/" + nid, token).result_int() == 404);

        // Trash listings carry a days-left countdown while retention is on.
        // (Re-trash a node for the countdown assertions below.)
        const auto again = send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/nodes", token,
                                json::serialize(json::object{{"name", "junk2"}, {"kind", "dir"}}));
        nid = std::string{json::parse(again.body()).as_object().at("id").as_string()};
        REQUIRE(send(s.port, http::verb::delete_, "/api/v1/nodes/" + nid, token).result_int() ==
                204);
        const auto listed =
            send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/nodes?trashed=1", token);
        REQUIRE(listed.result_int() == 200);
        CHECK(json::parse(listed.body())
                  .as_array()
                  .at(0)
                  .as_object()
                  .at("trash_days_left")
                  .as_int64() == 30);

        // Backdate the trash entry and run GC with a two-day window: purged.
        ether::test::run(pool.query(
            "UPDATE nodes SET deleted_at = now() - interval '5 days' WHERE id = $1::uuid", {nid}));
        REQUIRE(send(s.port, http::verb::patch, "/api/v1/admin/settings", token,
                     json::serialize(json::object{{"trash_grace_days", 2}}))
                    .result_int() == 200);
        const auto gc = send(s.port, http::verb::post, "/api/v1/admin/gc", token, "{}");
        REQUIRE(gc.result_int() == 200);
        CHECK(json::parse(gc.body()).as_object().at("trash_purged").as_int64() == 1);
        CHECK(send(s.port, http::verb::get, "/api/v1/nodes/" + nid, token).result_int() == 404);

        // 0 keeps trash forever: a backdated entry survives GC.
        const auto kept = send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/nodes", token,
                               json::serialize(json::object{{"name", "keeper"}, {"kind", "dir"}}));
        const std::string kid =
            std::string{json::parse(kept.body()).as_object().at("id").as_string()};
        REQUIRE(send(s.port, http::verb::delete_, "/api/v1/nodes/" + kid, token).result_int() ==
                204);
        ether::test::run(pool.query(
            "UPDATE nodes SET deleted_at = now() - interval '90 days' WHERE id = $1::uuid", {kid}));
        REQUIRE(send(s.port, http::verb::patch, "/api/v1/admin/settings", token,
                     json::serialize(json::object{{"trash_grace_days", 0}}))
                    .result_int() == 200);
        const auto gc2 = send(s.port, http::verb::post, "/api/v1/admin/gc", token, "{}");
        REQUIRE(gc2.result_int() == 200);
        CHECK(json::parse(gc2.body()).as_object().at("trash_purged").as_int64() == 0);
        const auto kept_list =
            send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/nodes?trashed=1", token);
        CHECK(json::parse(kept_list.body()).as_array().size() == 1);
        CHECK(json::parse(kept_list.body())
                  .as_array()
                  .at(0)
                  .as_object()
                  .if_contains("trash_days_left") == nullptr);

        // Restore the default for the next section run.
        ether::test::run(
            pool.exec("UPDATE settings SET value = '30'::jsonb WHERE key = 'trash_grace_days'"));
    }

    SECTION("universal trash spans spaces and labels the source") {
        auto make_space = [&](const std::string& name) {
            const auto res = send(s.port, http::verb::post, "/api/v1/spaces", token,
                                  json::serialize(json::object{{"name", name}}));
            REQUIRE(res.result_int() == 201);
            return std::string{json::parse(res.body()).as_object().at("id").as_string()};
        };
        auto trash_node_in = [&](const std::string& sid, const std::string& name) {
            const auto res =
                send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/nodes", token,
                     json::serialize(json::object{{"name", name}, {"kind", "dir"}}));
            REQUIRE(res.result_int() == 201);
            const std::string nid =
                std::string{json::parse(res.body()).as_object().at("id").as_string()};
            REQUIRE(send(s.port, http::verb::delete_, "/api/v1/nodes/" + nid, token).result_int() ==
                    204);
            return nid;
        };
        const std::string sid_a = make_space("Alpha space");
        const std::string sid_b = make_space("Beta space");
        trash_node_in(sid_a, "uni-a");
        trash_node_in(sid_b, "uni-b");

        const auto trash = send(s.port, http::verb::get, "/api/v1/trash", token);
        REQUIRE(trash.result_int() == 200);
        const auto items = json::parse(trash.body()).as_array();
        const auto find = [&](const char* name) -> const json::object* {
            for (const auto& item : items) {
                if (item.as_object().at("name").as_string() == name) {
                    return &item.as_object();
                }
            }
            return nullptr;
        };
        const json::object* a = find("uni-a");
        const json::object* b = find("uni-b");
        REQUIRE(a != nullptr);
        REQUIRE(b != nullptr);
        CHECK(a->at("space_name").as_string() == "Alpha space");
        CHECK(b->at("space_name").as_string() == "Beta space");
        CHECK(a->at("trash_days_left").as_int64() == 30);
        CHECK(a->at("is_dir").as_bool() == true);

        // Soft-deleting a space hides its trash from the universal listing.
        REQUIRE(send(s.port, http::verb::delete_, "/api/v1/spaces/" + sid_b, token).result_int() ==
                204);
        const auto after = send(s.port, http::verb::get, "/api/v1/trash", token);
        REQUIRE(after.result_int() == 200);
        CHECK(after.body().find("uni-b") == std::string::npos);
        CHECK(after.body().find("uni-a") != std::string::npos);
    }

    SECTION("space reordering persists and validates") {
        auto space_ids = [&] {
            const auto res = send(s.port, http::verb::get, "/api/v1/spaces", token);
            REQUIRE(res.result_int() == 200);
            std::vector<std::string> ids;
            for (const auto& sp : json::parse(res.body()).as_array()) {
                ids.push_back(std::string{sp.as_object().at("id").as_string()});
            }
            return ids;
        };
        const auto put = [&](const std::vector<std::string>& ids) {
            json::array arr;
            for (const auto& id : ids) {
                arr.push_back(json::string{id});
            }
            return send(s.port, http::verb::put, "/api/v1/spaces/order", token,
                        json::serialize(json::object{{"ids", arr}}));
        };

        // Each section starts from the truncated fixture: make some spaces.
        for (const char* name : {"One", "Two", "Three"}) {
            REQUIRE(send(s.port, http::verb::post, "/api/v1/spaces", token,
                         json::serialize(json::object{{"name", name}}))
                        .result_int() == 201);
        }

        // Reverse the whole list; the listing follows the new order.
        const std::vector<std::string> before = space_ids();
        REQUIRE(before.size() == 3);
        const std::vector<std::string> reversed(before.rbegin(), before.rend());
        REQUIRE(put(reversed).result_int() == 200);
        CHECK(space_ids() == reversed);

        // A newly created space appends at the end.
        REQUIRE(send(s.port, http::verb::post, "/api/v1/spaces", token,
                     json::serialize(json::object{{"name", "Zzz tail"}}))
                    .result_int() == 201);
        const std::vector<std::string> after = space_ids();
        REQUIRE(after.size() == reversed.size() + 1);
        CHECK(std::find(before.begin(), before.end(), after.back()) == before.end());

        // Validation: duplicates and partial lists are rejected, order unchanged.
        std::vector<std::string> dup = reversed;
        dup.push_back(dup.front());
        CHECK(put(dup).result_int() == 400);
        std::vector<std::string> partial = reversed;
        CHECK(put(partial).result_int() == 400);
        CHECK(space_ids() == after);
    }
}
