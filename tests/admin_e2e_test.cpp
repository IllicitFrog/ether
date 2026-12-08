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
#include <ether/plugin/manager.hpp>
#include <ether/store/store.hpp>
#include <ether/sync/routes.hpp>

#include "support.hpp"

namespace {

namespace beast = boost::beast;
namespace http = beast::http;
namespace net = boost::asio;
namespace json = boost::json;
namespace db = ether::db;

using body_request = http::request<http::string_body>;
using body_response = http::response<http::string_body>;

struct admin_stack {
    ether::http::registry metrics;
    ether::http::router api;
    ether::http::ws_hub hub;
    ether::store::store storage;
    ether::plugin::manager plugins;
    net::io_context io;
    std::unique_ptr<ether::http::server> server;
    std::thread runner;
    std::string port;

    admin_stack(db::pool& pool, const std::filesystem::path& store_root,
                const std::filesystem::path& plugins_root)
        : storage(ether::store::storage_params{.root = store_root,
                                               .zstd_level = 3,
                                               .encryption = true,
                                               .chunking = {64 * 1024, 128 * 1024, 512 * 1024}},
                  pool),
          plugins{plugins_root} {
        ether::test::run(storage.open());
        (void)plugins.load_all();
        etherd::wire_api_routes(api, pool, {.time_cost = 1, .memory_kib = 8192, .parallelism = 1});
        ether::sync::wire_sync_routes(api, pool, storage, &plugins);
        ether::http::ws_config events_ws = ether::sync::make_ws_config(pool);
        server = std::make_unique<ether::http::server>(
            io, ether::http::server::endpoint{"127.0.0.1", 0}, api, metrics, std::nullopt, &hub,
            &events_ws, 9 * 1024 * 1024);
        port = std::to_string(server->port());
        server->start();
        runner = std::thread{[this] { io.run(); }};
    }

    ~admin_stack() {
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

} // namespace

TEST_CASE("admin api manages users, plugins, gc and audit log") {
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.migrate(db::embedded_migrations()));
    ether::test::run(pool.exec("TRUNCATE chunks, users, spaces, nodes, versions, journal, "
                               "chunk_refs, shares, grants, groups, group_members, "
                               "plugin_records, photo_thumbnails, audit_log, plugin_state "
                               "CASCADE"));
    temp_dir store{"ether-admin-"};
    const std::filesystem::path plugins_root = std::string{ETHER_SOURCE_DIR} + "/plugins";
    admin_stack s{pool, store.path, plugins_root};

    // Register a regular user and promote to admin for the test.
    REQUIRE(send(s.port, http::verb::post, "/api/v1/auth/register", "",
                 json::serialize(
                     json::object{{"email", "boss@example.com"}, {"password", "admin pass 123"}}))
                .result_int() == 201);
    const auto boss_login = send(s.port, http::verb::post, "/api/v1/auth/login", "",
                                 json::serialize(json::object{{"email", "boss@example.com"},
                                                              {"password", "admin pass 123"}}));
    const std::string boss_token =
        std::string{json::parse(boss_login.body()).as_object().at("token").as_string()};

    // Regular users are rejected from /api/v1/admin/*.
    CHECK(send(s.port, http::verb::get, "/api/v1/admin/stats", boss_token).result_int() == 403);

    // Promote boss to admin.
    ether::test::run(pool.exec("UPDATE users SET role = 'admin' WHERE email = 'boss@example.com'"));

    const auto stats = send(s.port, http::verb::get, "/api/v1/admin/stats", boss_token);
    REQUIRE(stats.result_int() == 200);
    CHECK(json::parse(stats.body()).as_object().at("users").as_int64() == 1);

    // Create a second user, log them in, then disable them and verify lockout.
    const auto created = send(s.port, http::verb::post, "/api/v1/admin/users", boss_token,
                              json::serialize(json::object{{"email", "bob@example.com"},
                                                           {"password", "bob pass 123"},
                                                           {"quota_bytes", 1024 * 1024}}));
    REQUIRE(created.result_int() == 201);
    const std::string bob_id =
        std::string{json::parse(created.body()).as_object().at("id").as_string()};

    const auto bob_login = send(
        s.port, http::verb::post, "/api/v1/auth/login", "",
        json::serialize(json::object{{"email", "bob@example.com"}, {"password", "bob pass 123"}}));
    REQUIRE(bob_login.result_int() == 200);
    const std::string bob_token =
        std::string{json::parse(bob_login.body()).as_object().at("token").as_string()};

    REQUIRE(send(s.port, http::verb::patch, "/api/v1/admin/users/" + bob_id, boss_token,
                 json::serialize(json::object{{"disabled", true}}))
                .result_int() == 200);
    CHECK(send(s.port, http::verb::get, "/api/v1/me", bob_token).result_int() == 401);
    CHECK(send(s.port, http::verb::post, "/api/v1/auth/login", "",
               json::serialize(
                   json::object{{"email", "bob@example.com"}, {"password", "bob pass 123"}}))
              .result_int() == 401);

    // Disable board plugin: disappears from /api/v1/plugins and blocks creation.
    REQUIRE(send(s.port, http::verb::patch, "/api/v1/admin/plugins/board", boss_token,
                 json::serialize(json::object{{"enabled", false}}))
                .result_int() == 200);
    const auto pub_plugins = send(s.port, http::verb::get, "/api/v1/plugins", boss_token);
    CHECK(pub_plugins.body().find("\"board\"") == std::string::npos);
    CHECK(send(s.port, http::verb::post, "/api/v1/spaces", boss_token,
               json::serialize(json::object{{"name", "Blocked"}, {"kind", "board"}}))
              .result_int() == 400);

    // Re-enable + hot-reload + GC.
    REQUIRE(send(s.port, http::verb::patch, "/api/v1/admin/plugins/board", boss_token,
                 json::serialize(json::object{{"enabled", true}}))
                .result_int() == 200);
    REQUIRE(send(s.port, http::verb::post, "/api/v1/admin/plugins/reload", boss_token, "{}")
                .result_int() == 200);
    REQUIRE(send(s.port, http::verb::post, "/api/v1/admin/gc", boss_token, "{}").result_int() ==
            200);

    // Audit log recorded the admin actions.
    const auto audit = send(s.port, http::verb::get, "/api/v1/admin/audit?limit=50", boss_token);
    REQUIRE(audit.result_int() == 200);
    CHECK(audit.body().find("admin.user.create") != std::string::npos);
    CHECK(audit.body().find("admin.plugin.disable") != std::string::npos);
    CHECK(audit.body().find("admin.gc") != std::string::npos);
}
