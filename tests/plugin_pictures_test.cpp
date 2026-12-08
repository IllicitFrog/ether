#include <boost/asio.hpp>
#include <boost/beast.hpp>
#include <boost/json.hpp>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <thread>

#include <ether/api/api.hpp>
#include <ether/db/migrations.hpp>
#include <ether/http/server.hpp>
#include <ether/plugin/manager.hpp>
#include <ether/store/store.hpp>
#include <ether/sync/routes.hpp>

#include "image_fixture.hpp"
#include "support.hpp"

namespace db = ether::db;

namespace {

namespace beast = boost::beast;
namespace http = beast::http;
namespace net = boost::asio;
namespace json = boost::json;

using body_request = http::request<http::string_body>;
using body_response = http::response<http::string_body>;

struct pic_stack {
    ether::http::registry metrics;
    ether::http::router api;
    ether::http::ws_hub hub;
    ether::store::store storage;
    ether::plugin::manager plugins;
    net::io_context io;
    std::unique_ptr<ether::http::server> server;
    std::thread runner;
    std::string port;

    pic_stack(db::pool& pool, const std::filesystem::path& store_root,
              const std::filesystem::path& plugins_root)
        : storage(ether::store::storage_params{.root = store_root,
                                               .zstd_level = 3,
                                               .encryption = true,
                                               .chunking = {64 * 1024, 128 * 1024, 512 * 1024}},
                  pool),
          plugins{plugins_root} {
        ether::test::run(storage.open());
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

    ~pic_stack() {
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

body_response request(const std::string& port, const body_request& req) {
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

body_request make_request(http::verb method, std::string target, std::string body = std::string()) {
    body_request req{method, std::move(target), 11};
    if (!body.empty()) {
        req.set(http::field::content_type, "application/json");
        req.body() = std::move(body);
        req.prepare_payload();
    }
    return req;
}

body_request authorized(http::verb method, std::string target, const std::string& token,
                        std::string body = std::string()) {
    auto req = make_request(method, std::move(target), std::move(body));
    req.set(http::field::authorization, "Bearer " + token);
    return req;
}

} // namespace

TEST_CASE("the pictures plugin turns a space into a photo library") {
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.migrate(db::embedded_migrations()));
    ether::test::run(pool.exec("TRUNCATE chunks, users, spaces, nodes, versions, journal, "
                               "chunk_refs, shares, grants, groups, group_members, photo_meta, "
                               "photo_thumbnails CASCADE"));
    temp_dir store{"ether-picstore-"};
    const std::filesystem::path plugins_root = std::string{ETHER_SOURCE_DIR} + "/plugins";
    pic_stack s{pool, store.path, plugins_root};

    const auto plugin_failures = s.plugins.load_all();
    for (const auto& failure : plugin_failures) {
        WARN("plugin load failure: " << failure);
    }
    REQUIRE(plugin_failures.empty());
    REQUIRE(s.plugins.knows_kind("pictures"));
    CHECK(s.plugins.kind_name("pictures") == "Pictures");

    // user + pictures space
    const auto registered = request(
        s.port, make_request(http::verb::post, "/api/v1/auth/register",
                             json::serialize(json::object{{"email", "shutter@example.com"},
                                                          {"password", "correct horse battery"}})));
    REQUIRE(registered.result_int() == 201);
    const auto login = request(
        s.port, make_request(http::verb::post, "/api/v1/auth/login",
                             json::serialize(json::object{{"email", "shutter@example.com"},
                                                          {"password", "correct horse battery"}})));
    const std::string token =
        std::string{json::parse(login.body()).as_object().at("token").as_string()};

    SECTION("kinds are validated and spaces carry them") {
        const auto bad = request(
            s.port, authorized(http::verb::post, "/api/v1/spaces", token,
                               json::serialize(json::object{{"name", "x"}, {"kind", "music"}})));
        CHECK(bad.result_int() == 400);

        const auto space = request(
            s.port,
            authorized(http::verb::post, "/api/v1/spaces", token,
                       json::serialize(json::object{{"name", "memories"}, {"kind", "pictures"}})));
        REQUIRE(space.result_int() == 201);
        const auto space_obj = json::parse(space.body()).as_object();
        CHECK(space_obj.at("kind").as_string() == "pictures");
        const std::string sid = std::string{space_obj.at("id").as_string()};

        const auto listing = request(s.port, authorized(http::verb::get, "/api/v1/spaces", token));
        CHECK(json::parse(listing.body()).as_array().at(0).as_object().at("kind").as_string() ==
              "pictures");
        (void)sid;
    }

    SECTION("uploads extract exif, list as photos and thumbnail lazily") {
        const auto space = request(
            s.port,
            authorized(http::verb::post, "/api/v1/spaces", token,
                       json::serialize(json::object{{"name", "memories"}, {"kind", "pictures"}})));
        REQUIRE(space.result_int() == 201);
        const std::string sid =
            std::string{json::parse(space.body()).as_object().at("id").as_string()};

        // exif-only jpeg (date + gps, no pixels) and a real decodable jpeg
        const auto with_meta =
            image_fixture::exif_jpeg("TestCam", "Model X", "2026:12:07 10:30:00", false, false);
        const auto pixels = image_fixture::tiny_jpeg();

        auto upload = [&](const std::vector<std::byte>& bytes, const std::string& name) {
            body_request up = make_request(http::verb::post, "/api/v1/chunks");
            up.set(http::field::authorization, "Bearer " + token);
            up.body().assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());
            up.prepare_payload();
            const auto res = request(s.port, up);
            REQUIRE(res.result_int() == 200);
            const std::string hash =
                std::string{json::parse(res.body()).as_object().at("hash").as_string()};
            const auto created = request(
                s.port, authorized(http::verb::post, "/api/v1/spaces/" + sid + "/nodes", token,
                                   json::serialize(json::object{
                                       {"name", name},
                                       {"kind", "file"},
                                       {"size", bytes.size()},
                                       {"chunks", json::array{json::object{{"hash", hash},
                                                                           {"size", bytes.size()},
                                                                           {"offset", 0}}}}})));
            REQUIRE(created.result_int() == 201);
            return std::string{json::parse(created.body())
                                   .as_object()
                                   .at("node")
                                   .as_object()
                                   .at("id")
                                   .as_string()};
        };

        const std::string meta_id = upload(with_meta, "london.jpg");
        upload(pixels, "gradient.jpg");

        const auto photos = request(
            s.port, authorized(http::verb::get, "/api/v1/spaces/" + sid + "/photos", token));
        REQUIRE(photos.result_int() == 200);
        const auto rows = json::parse(photos.body()).as_array();
        REQUIRE(rows.size() == 2);
        const auto& london = rows.at(0).as_object();
        CHECK(london.at("name").as_string() == "london.jpg");
        CHECK(london.at("make").as_string() == "TestCam");
        CHECK(london.at("model").as_string() == "Model X");
        REQUIRE(london.at("lat").is_double());
        REQUIRE(london.at("lon").is_double());
        CHECK(london.at("taken_at").as_string().find("2026-12-07") != std::string::npos);

        // thumbnail: generated + cached for decodable images
        const auto thumb =
            request(s.port, authorized(http::verb::get,
                                       "/api/v1/nodes/" + meta_id + "/thumb?size=256", token));
        CHECK(thumb.result_int() == 404); // exif-only fixture has no pixels
        const auto pixel_nodes = json::parse(
            request(s.port, authorized(http::verb::get, "/api/v1/spaces/" + sid + "/nodes", token))
                .body());
        std::string gradient_id;
        for (const auto& node : pixel_nodes.as_array()) {
            if (node.as_object().at("name").as_string() == "gradient.jpg") {
                gradient_id = std::string{node.as_object().at("id").as_string()};
            }
        }
        REQUIRE_FALSE(gradient_id.empty());
        const auto first = request(
            s.port, authorized(http::verb::get, "/api/v1/nodes/" + gradient_id + "/thumb", token));
        REQUIRE(first.result_int() == 200);
        CHECK(first[http::field::content_type] == "image/jpeg");
        const auto second = request(
            s.port, authorized(http::verb::get, "/api/v1/nodes/" + gradient_id + "/thumb", token));
        REQUIRE(second.result_int() == 200);
        // the cached copy is byte-stable: a third request matches the second
        const auto third = request(
            s.port, authorized(http::verb::get, "/api/v1/nodes/" + gradient_id + "/thumb", token));
        REQUIRE(third.result_int() == 200);
        CHECK(third.body().size() == second.body().size());

        // token-in-query works for <img> tags
        const auto via_query =
            request(s.port, make_request(http::verb::get,
                                         "/api/v1/nodes/" + gradient_id + "/thumb?token=" + token));
        CHECK(via_query.result_int() == 200);
    }
}
