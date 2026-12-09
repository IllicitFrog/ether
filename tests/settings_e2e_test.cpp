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

struct temp_dir {
    std::filesystem::path path;
    explicit temp_dir(const std::string& tag) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = std::filesystem::temp_directory_path() / (tag + std::to_string(stamp));
        std::filesystem::create_directories(path);
    }
    ~temp_dir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

body_response send(const std::string& port, http::verb method, std::string target,
                   const std::string& token = {}, std::string body = {}) {
    body_request req{method, std::move(target), 11};
    if (!token.empty()) {
        req.set(http::field::authorization, "Bearer " + token);
    }
    if (!body.empty()) {
        req.set(http::field::content_type, "application/json");
        req.body() = std::move(body);
        req.prepare_payload();
    }
    net::io_context io;
    beast::tcp_stream stream{io};
    stream.connect(net::ip::tcp::resolver{io}.resolve("127.0.0.1", port));
    http::write(stream, req);
    beast::flat_buffer buffer;
    body_response res;
    http::read(stream, buffer, res);
    boost::system::error_code ec;
    stream.socket().shutdown(net::ip::tcp::socket::shutdown_both, ec);
    return res;
}

std::string login_token(const std::string& port, const std::string& email,
                        const std::string& password) {
    const auto res = send(port, http::verb::post, "/api/v1/auth/login", "",
                          json::serialize(json::object{{"email", email}, {"password", password}}));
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
                 json::serialize(
                     json::object{{"email", "sam@example.com"}, {"password", "first password"}}))
                .result_int() == 201);
    std::string token = login_token(s.port, "sam@example.com", "first password");
    REQUIRE(!token.empty());

    // A second session that must die when the password changes.
    const std::string other_token = login_token(s.port, "sam@example.com", "first password");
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
        CHECK(login_token(s.port, "sam@example.com", "first password").empty());
        token = login_token(s.port, "sam@example.com", "second password");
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
        ether::test::run(
            pool.exec("UPDATE users SET role = 'admin' WHERE email = 'sam@example.com'"));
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
}
