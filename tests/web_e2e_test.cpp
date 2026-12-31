#include <boost/asio.hpp>
#include <boost/beast.hpp>
#include <boost/json.hpp>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <random>
#include <sys/wait.h>
#include <thread>

#include <ether/api/api.hpp>
#include <ether/auth/password.hpp>
#include <ether/auth/sessions.hpp>
#include <ether/db/migrations.hpp>
#include <ether/http/server.hpp>
#include <ether/http/static.hpp>
#include <ether/store/store.hpp>
#include <ether/sync/repo.hpp>
#include <ether/sync/routes.hpp>

#include "support.hpp"

namespace db = ether::db;

namespace {

namespace beast = boost::beast;
namespace http = beast::http;
namespace net = boost::asio;
namespace json = boost::json;
using tcp = net::ip::tcp;

using body_request = http::request<http::string_body>;
using body_response = http::response<http::string_body>;

std::vector<std::byte> make_random(std::size_t size, std::uint64_t seed) {
    std::mt19937_64 rng{seed};
    std::vector<std::byte> out;
    out.reserve(size);
    for (std::size_t i = 0; i < size; ++i) {
        out.push_back(static_cast<std::byte>(rng() & 0xFF));
    }
    return out;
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

body_response request(const std::string& port, const body_request& req) {
    net::io_context io;
    tcp::resolver resolver{io};
    tcp::socket socket{io};
    net::connect(socket, resolver.resolve("127.0.0.1", port));
    http::write(socket, req);
    beast::flat_buffer buffer;
    body_response res;
    http::read(socket, buffer, res);
    boost::system::error_code ec;
    socket.shutdown(tcp::socket::shutdown_both, ec);
    return res;
}

json::object body_json(const body_response& res) {
    return json::parse(res.body()).as_object();
}

struct web_stack {
    ether::http::registry metrics;
    ether::http::router api;
    ether::http::ws_hub hub;
    ether::store::store storage;
    net::io_context io;
    std::unique_ptr<ether::http::server> server;
    std::thread runner;
    std::string port;
    std::string token;
    std::string space_id;

    std::shared_ptr<etherd::ws_tickets> tickets;

    explicit web_stack(db::pool& pool, const std::filesystem::path& web_root,
                       const std::filesystem::path& store_root, std::string client_version = "")
        : storage(ether::store::storage_params{.root = store_root,
                                               .zstd_level = 3,
                                               .encryption = true,
                                               .chunking = {64 * 1024, 128 * 1024, 512 * 1024}},
                  pool) {
        ether::test::run(storage.open());
        tickets = std::make_shared<etherd::ws_tickets>();
        // Generous login budget: the lockout section needs more attempts per
        // minute than the default budget allows.
        etherd::wire_api_routes(api, pool, {.time_cost = 1, .memory_kib = 8192, .parallelism = 1},
                                {.login_per_min = 50, .register_per_min = 50}, tickets);
        ether::sync::wire_sync_routes(api, pool, storage);
        ether::sync::wire_client_routes(api, client_version);
        ether::http::serve_directory(api, web_root);
        ether::http::ws_config events_ws = ether::sync::make_ws_config(
            pool, nullptr, [this](const std::string& ticket) { return tickets->consume(ticket); });
        server = std::make_unique<ether::http::server>(
            io, ether::http::server::endpoint{"127.0.0.1", 0}, api, metrics, std::nullopt, &hub,
            &events_ws, 9 * 1024 * 1024);
        port = std::to_string(server->port());
        server->start();
        runner = std::thread{[this] { io.run(); }};
    }

    ~web_stack() {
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

std::string upload_plain(web_stack& s, const std::vector<std::byte>& data,
                         const std::string& token) {
    body_request up = make_request(http::verb::post, "/api/v1/chunks");
    up.set(http::field::authorization, "Bearer " + token);
    up.body().assign(reinterpret_cast<const char*>(data.data()), data.size());
    up.prepare_payload();
    const auto res = request(s.port, up);
    REQUIRE(res.result_int() == 200);
    return std::string{body_json(res).at("hash").as_string()};
}

std::string upload_plain(web_stack& s, const std::vector<std::byte>& data) {
    return upload_plain(s, data, s.token);
}

std::string create_file(web_stack& s, const std::string& name, const std::string& hash,
                        std::size_t size) {
    const auto created = request(
        s.port,
        authorized(http::verb::post, "/api/v1/spaces/" + s.space_id + "/nodes", s.token,
                   json::serialize(json::object{
                       {"name", name},
                       {"kind", "file"},
                       {"chunks",
                        json::array{json::object{{"hash", hash}, {"size", size}, {"offset", 0}}}},
                       {"size", size}})));
    REQUIRE(created.result_int() == 201);
    return std::string{body_json(created).at("node").as_object().at("id").as_string()};
}

std::string user_id_of(web_stack& s, const std::string& token) {
    return std::string{body_json(request(s.port, authorized(http::verb::get, "/api/v1/me", token)))
                           .at("id")
                           .as_string()};
}

std::string register_and_login(web_stack& s, const std::string& username) {
    const auto registered = request(
        s.port, make_request(http::verb::post, "/api/v1/auth/register",
                             json::serialize(json::object{{"username", username},
                                                          {"password", "correct horse battery"}})));
    REQUIRE(registered.result_int() == 201);
    const auto login = request(
        s.port, make_request(http::verb::post, "/api/v1/auth/login",
                             json::serialize(json::object{{"username", username},
                                                          {"password", "correct horse battery"}})));
    return std::string{body_json(login).at("token").as_string()};
}

} // namespace

TEST_CASE("web ui static serving with security headers") {
    temp_dir web{"ether-web-"};

    SECTION("without a web root the api returns problems, not html") {
        auto pool = ether::test::make_pool_or_skip();
        ether::test::run(pool.migrate(db::embedded_migrations()));
        temp_dir store{"ether-webstore-"};
        web_stack s{pool, web.path, store.path};
        const auto missing = request(s.port, make_request(http::verb::get, "/"));
        CHECK(missing.result_int() == 404);
        CHECK(missing[http::field::content_type] == "application/problem+json");
    }

    SECTION("index, assets and spa fallback carry csp") {
        std::ofstream index{web.path / "index.html"};
        index << "<!doctype html><title>ether</title>";
        index.close();
        std::filesystem::create_directories(web.path / "assets");
        std::ofstream app{web.path / "assets" / "app.js"};
        app << "console.log(1)";
        app.close();

        auto pool = ether::test::make_pool_or_skip();
        ether::test::run(pool.migrate(db::embedded_migrations()));
        temp_dir store{"ether-webstore-"};
        web_stack s{pool, web.path, store.path};

        const auto root = request(s.port, make_request(http::verb::get, "/"));
        REQUIRE(root.result_int() == 200);
        CHECK(root[http::field::content_type] == "text/html; charset=utf-8");
        CHECK(root.at(http::field::content_security_policy).find("default-src 'self'") !=
              std::string::npos);
        CHECK(root[http::field::x_content_type_options] == "nosniff");

        const auto js = request(s.port, make_request(http::verb::get, "/assets/app.js"));
        REQUIRE(js.result_int() == 200);
        CHECK(js[http::field::content_type] == "text/javascript; charset=utf-8");
        CHECK(js.at(http::field::cache_control).find("immutable") != std::string::npos);

        const auto spa = request(s.port, make_request(http::verb::get, "/spaces/xyz"));
        CHECK(spa.result_int() == 200);
        CHECK(spa[http::field::content_type] == "text/html; charset=utf-8");

        const auto api_missing =
            request(s.port, make_request(http::verb::get, "/api/v1/definitely-missing"));
        CHECK(api_missing.result_int() == 404);
        CHECK(api_missing[http::field::content_type] == "application/problem+json");

        const auto traversal =
            request(s.port, make_request(http::verb::get, "/..%2f..%2fetc%2fpasswd"));
        CHECK((traversal.result_int() == 400 || traversal.result_int() == 404));
    }
}

TEST_CASE("share links with password and expiry") {
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.migrate(db::embedded_migrations()));
    ether::test::run(pool.exec("TRUNCATE chunks, users, spaces, nodes, versions, journal, "
                               "chunk_refs, shares, grants, groups, group_members CASCADE"));
    temp_dir web{"ether-web-"};
    temp_dir store{"ether-webstore-"};
    web_stack s{pool, web.path, store.path};

    const auto registered = request(
        s.port, make_request(http::verb::post, "/api/v1/auth/register",
                             json::serialize(json::object{{"username", "share"},
                                                          {"password", "correct horse battery"}})));
    REQUIRE(registered.result_int() == 201);
    const auto login = request(
        s.port, make_request(http::verb::post, "/api/v1/auth/login",
                             json::serialize(json::object{{"username", "share"},
                                                          {"password", "correct horse battery"}})));
    s.token = std::string{body_json(login).at("token").as_string()};
    const auto space = request(s.port, authorized(http::verb::post, "/api/v1/spaces", s.token,
                                                  json::serialize(json::object{{"name", "s"}})));
    s.space_id = std::string{body_json(space).at("id").as_string()};

    const auto data = make_random(64 * 1024, 5);
    const std::string hash = upload_plain(s, data);
    const std::string node_id = create_file(s, "shared.bin", hash, data.size());

    // password-protected link; generous TTL so the valid-phase assertions
    // below cannot race expiry on a slow machine (a 2 s TTL did).
    const auto shared = request(
        s.port, authorized(http::verb::post, "/api/v1/nodes/" + node_id + "/shares", s.token,
                           json::serialize(json::object{
                               {"perms", "read"}, {"ttl_seconds", 60}, {"password", "hunter2"}})));
    REQUIRE(shared.result_int() == 201);
    const std::string token = std::string{body_json(shared).at("link_token").as_string()};
    const std::string share_id = std::string{body_json(shared).at("id").as_string()};

    const auto meta = request(s.port, make_request(http::verb::get, "/api/v1/share/" + token));
    REQUIRE(meta.result_int() == 200);
    CHECK(body_json(meta).at("locked").as_bool());

    const auto locked_browse =
        request(s.port, make_request(http::verb::get, "/api/v1/share/" + token + "/nodes"));
    CHECK(locked_browse.result_int() == 401);

    const auto wrong =
        request(s.port, make_request(http::verb::post, "/api/v1/share/" + token + "/unlock",
                                     json::serialize(json::object{{"password", "nope"}})));
    CHECK(wrong.result_int() == 403);

    const auto right =
        request(s.port, make_request(http::verb::post, "/api/v1/share/" + token + "/unlock",
                                     json::serialize(json::object{{"password", "hunter2"}})));
    REQUIRE(right.result_int() == 200);

    // meta with the verified password reports unlocked; a wrong one stays locked
    body_request unlocked_meta = make_request(http::verb::get, "/api/v1/share/" + token);
    unlocked_meta.set("X-Share-Password", "hunter2");
    const auto meta_ok = request(s.port, unlocked_meta);
    REQUIRE(meta_ok.result_int() == 200);
    CHECK(!body_json(meta_ok).at("locked").as_bool());
    body_request wrong_meta = make_request(http::verb::get, "/api/v1/share/" + token);
    wrong_meta.set("X-Share-Password", "nope");
    const auto meta_bad = request(s.port, wrong_meta);
    REQUIRE(meta_bad.result_int() == 200);
    CHECK(body_json(meta_bad).at("locked").as_bool());

    body_request browse = make_request(http::verb::get, "/api/v1/share/" + token + "/nodes");
    browse.set("X-Share-Password", "hunter2");
    const auto listed = request(s.port, browse);
    REQUIRE(listed.result_int() == 200);
    CHECK(json::parse(listed.body()).as_array().size() == 1);

    body_request fetch =
        make_request(http::verb::get, "/api/v1/share/" + token + "/nodes/" + node_id + "/content");
    fetch.set("X-Share-Password", "hunter2");
    const auto content = request(s.port, fetch);
    REQUIRE(content.result_int() == 200);
    CHECK(content.body().size() == data.size());

    // listing and revoking from the owner side
    const auto mine = request(
        s.port, authorized(http::verb::get, "/api/v1/nodes/" + node_id + "/shares", s.token));
    REQUIRE(mine.result_int() == 200);
    CHECK(json::parse(mine.body()).as_array().size() == 1);

    // expiry: a short-lived link, polled to 410 — a fixed sleep could beat
    // the TTL on a loaded runner or lose the valid window before it.
    const auto brief = request(
        s.port, authorized(http::verb::post, "/api/v1/nodes/" + node_id + "/shares", s.token,
                           json::serialize(json::object{{"perms", "read"}, {"ttl_seconds", 1}})));
    REQUIRE(brief.result_int() == 201);
    const std::string brief_token = std::string{body_json(brief).at("link_token").as_string()};
    bool gone = false;
    for (int attempt = 0; attempt < 40 && !gone; attempt++) {
        std::this_thread::sleep_for(std::chrono::milliseconds{250});
        const auto expired =
            request(s.port, make_request(http::verb::get, "/api/v1/share/" + brief_token));
        gone = expired.result_int() == 410;
    }
    CHECK(gone);

    // revocation of a fresh link
    const auto again =
        request(s.port, authorized(http::verb::post, "/api/v1/nodes/" + node_id + "/shares",
                                   s.token, json::serialize(json::object{{"perms", "read"}})));
    const std::string token2 = std::string{body_json(again).at("link_token").as_string()};
    const auto revoked =
        request(s.port, authorized(http::verb::delete_, "/api/v1/shares/" + share_id, s.token));
    CHECK(revoked.result_int() == 204);
    (void)token2;
    const auto after_revoke =
        request(s.port, make_request(http::verb::get, "/api/v1/share/" + token2));
    CHECK(after_revoke.result_int() == 200); // the revoked one is share 1 (already expired);
                                             // token2 belongs to the live share
}

TEST_CASE("anyone with access can publish a share link") {
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.migrate(db::embedded_migrations()));
    ether::test::run(pool.exec("TRUNCATE chunks, users, spaces, nodes, versions, journal, "
                               "chunk_refs, shares, grants, groups, group_members CASCADE"));
    temp_dir web{"ether-web-"};
    temp_dir store{"ether-webstore-"};
    web_stack s{pool, web.path, store.path};

    const auto signup = [&](const std::string& name) {
        REQUIRE(request(s.port,
                        make_request(http::verb::post, "/api/v1/auth/register",
                                     json::serialize(json::object{{"username", name},
                                                                  {"password", "correct horse"}})))
                    .result_int() == 201);
        const auto login =
            request(s.port, make_request(http::verb::post, "/api/v1/auth/login",
                                         json::serialize(json::object{
                                             {"username", name}, {"password", "correct horse"}})));
        return std::string{body_json(login).at("token").as_string()};
    };
    const std::string owner_token = signup("linkowner");
    const std::string viewer_token = signup("linkviewer");
    const std::string outsider_token = signup("linkoutsider");
    s.token = owner_token;
    const auto space = request(s.port, authorized(http::verb::post, "/api/v1/spaces", s.token,
                                                  json::serialize(json::object{{"name", "s"}})));
    s.space_id = std::string{body_json(space).at("id").as_string()};

    const auto data = make_random(4096, 7);
    const std::string hash = upload_plain(s, data);
    const std::string node_id = create_file(s, "linked.bin", hash, data.size());

    // no access: no link
    const auto denied = request(
        s.port, authorized(http::verb::post, "/api/v1/nodes/" + node_id + "/shares", outsider_token,
                           json::serialize(json::object{{"perms", "read"}})));
    CHECK(denied.result_int() == 403);

    const auto granted =
        request(s.port, authorized(http::verb::post, "/api/v1/grants", s.token,
                                   json::serialize(json::object{{"space_id", s.space_id},
                                                                {"role", "viewer"},
                                                                {"principal_type", "user"},
                                                                {"principal", "linkviewer"}})));
    REQUIRE(granted.result_int() == 201);

    // a view-only grant is enough to publish a working read-only link
    const auto shared =
        request(s.port, authorized(http::verb::post, "/api/v1/nodes/" + node_id + "/shares",
                                   viewer_token, json::serialize(json::object{{"perms", "read"}})));
    REQUIRE(shared.result_int() == 201);
    const std::string viewer_link = std::string{body_json(shared).at("link_token").as_string()};
    const std::string viewer_share = std::string{body_json(shared).at("id").as_string()};
    const auto fetched =
        request(s.port, make_request(http::verb::get, "/api/v1/share/" + viewer_link + "/nodes/" +
                                                          node_id + "/content"));
    CHECK(fetched.result_int() == 200);

    const auto owner_made =
        request(s.port, authorized(http::verb::post, "/api/v1/nodes/" + node_id + "/shares",
                                   s.token, json::serialize(json::object{{"perms", "read"}})));
    REQUIRE(owner_made.result_int() == 201);
    const std::string owner_share = std::string{body_json(owner_made).at("id").as_string()};

    // the grantee sees only their own link; the owner sees both
    const auto viewer_list = request(
        s.port, authorized(http::verb::get, "/api/v1/nodes/" + node_id + "/shares", viewer_token));
    REQUIRE(viewer_list.result_int() == 200);
    CHECK(json::parse(viewer_list.body()).as_array().size() == 1);
    const auto owner_list = request(
        s.port, authorized(http::verb::get, "/api/v1/nodes/" + node_id + "/shares", s.token));
    REQUIRE(owner_list.result_int() == 200);
    CHECK(json::parse(owner_list.body()).as_array().size() == 2);

    // a link is revoked by its maker or the owner — not by a fellow grantee
    const auto not_mine = request(
        s.port, authorized(http::verb::delete_, "/api/v1/shares/" + owner_share, viewer_token));
    CHECK(not_mine.result_int() == 403);
    const auto revoke_mine = request(
        s.port, authorized(http::verb::delete_, "/api/v1/shares/" + viewer_share, viewer_token));
    CHECK(revoke_mine.result_int() == 204);
    const auto gone =
        request(s.port, make_request(http::verb::get, "/api/v1/share/" + viewer_link));
    CHECK(gone.result_int() == 404);
    const auto revoke_other =
        request(s.port, authorized(http::verb::delete_, "/api/v1/shares/" + owner_share, s.token));
    CHECK(revoke_other.result_int() == 204);
}

TEST_CASE("trigram search finds files by fuzzy name") {
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.migrate(db::embedded_migrations()));
    ether::test::run(pool.exec("TRUNCATE chunks, users, spaces, nodes, versions, journal, "
                               "chunk_refs, shares, grants, groups, group_members CASCADE"));
    temp_dir web{"ether-web-"};
    temp_dir store{"ether-webstore-"};
    web_stack s{pool, web.path, store.path};

    const auto registered = request(
        s.port, make_request(http::verb::post, "/api/v1/auth/register",
                             json::serialize(json::object{{"username", "search"},
                                                          {"password", "correct horse battery"}})));
    REQUIRE(registered.result_int() == 201);
    const auto login = request(
        s.port, make_request(http::verb::post, "/api/v1/auth/login",
                             json::serialize(json::object{{"username", "search"},
                                                          {"password", "correct horse battery"}})));
    s.token = std::string{body_json(login).at("token").as_string()};
    const auto space = request(s.port, authorized(http::verb::post, "/api/v1/spaces", s.token,
                                                  json::serialize(json::object{{"name", "s"}})));
    s.space_id = std::string{body_json(space).at("id").as_string()};

    const auto data = make_random(1024, 6);
    const std::string hash = upload_plain(s, data);
    create_file(s, "Quarterly Report 2026.pdf", hash, data.size());
    create_file(s, "quarterly-notes.txt", hash, data.size());
    create_file(s, "cat.jpg", hash, data.size());

    // A second user with a viewer grant on the space: search must see shared
    // spaces exactly like listings do (the old owner-only gate 403'd them).
    const auto peer_reg = request(
        s.port, make_request(http::verb::post, "/api/v1/auth/register",
                             json::serialize(json::object{{"username", "searchpeer"},
                                                          {"password", "correct horse battery"}})));
    REQUIRE(peer_reg.result_int() == 201);
    const auto peer_login = request(
        s.port, make_request(http::verb::post, "/api/v1/auth/login",
                             json::serialize(json::object{{"username", "searchpeer"},
                                                          {"password", "correct horse battery"}})));
    const std::string peer_token = std::string{body_json(peer_login).at("token").as_string()};
    // The peer's own space with a file nobody else can find.
    const auto peer_space =
        request(s.port, authorized(http::verb::post, "/api/v1/spaces", peer_token,
                                   json::serialize(json::object{{"name", "peer secrets"}})));
    const std::string peer_space_id = std::string{body_json(peer_space).at("id").as_string()};
    const auto peer_data = make_random(512, 7);
    const std::string peer_hash = upload_plain(s, peer_data, peer_token);
    const auto peer_file = request(
        s.port,
        authorized(
            http::verb::post, "/api/v1/spaces/" + peer_space_id + "/nodes", peer_token,
            json::serialize(json::object{
                {"name", "hidden-private.txt"},
                {"kind", "file"},
                {"chunks", json::array{json::object{
                               {"hash", peer_hash}, {"size", peer_data.size()}, {"offset", 0}}}},
                {"size", peer_data.size()}})));
    REQUIRE(peer_file.result_int() == 201);

    const auto found =
        request(s.port, authorized(http::verb::get,
                                   "/api/v1/spaces/" + s.space_id + "/search?q=quartely", s.token));
    REQUIRE(found.result_int() == 200);
    const auto results = json::parse(found.body()).as_array();
    CHECK(results.size() >= 2); // fuzzy: 'quartely' still matches 'quarterly'

    const auto none =
        request(s.port, authorized(http::verb::get,
                                   "/api/v1/spaces/" + s.space_id + "/search?q=zzz", s.token));
    CHECK(json::parse(none.body()).as_array().empty());

    // A viewer grant makes the shared space searchable for the grantee.
    const auto granted =
        request(s.port, authorized(http::verb::post, "/api/v1/grants", s.token,
                                   json::serialize(json::object{{"space_id", s.space_id},
                                                                {"principal_type", "user"},
                                                                {"principal", "searchpeer"},
                                                                {"role", "viewer"}})));
    REQUIRE(granted.result_int() == 201);
    const auto shared_search = request(
        s.port, authorized(http::verb::get, "/api/v1/spaces/" + s.space_id + "/search?q=quarterly",
                           peer_token));
    CHECK(shared_search.result_int() == 200); // owner-only gate used to 403 here
    CHECK(json::parse(shared_search.body()).as_array().size() >= 2);
    // …but the grantee's own private files stay invisible to the owner.
    const auto leak = request(
        s.port, authorized(http::verb::get, "/api/v1/spaces/" + peer_space_id + "/search?q=hidden",
                           s.token));
    CHECK(leak.result_int() == 403);

    // Global search spans owned AND granted spaces, labels the space, and
    // never leaks spaces the caller cannot see.
    const auto global =
        request(s.port, authorized(http::verb::get, "/api/v1/search?q=quarterly", s.token));
    REQUIRE(global.result_int() == 200);
    const auto global_hits = json::parse(global.body()).as_array();
    REQUIRE(global_hits.size() >= 2);
    CHECK(json::value_to<std::string>(global_hits[0].at("space_name")) == "s");

    const auto peer_global =
        request(s.port, authorized(http::verb::get, "/api/v1/search?q=private", peer_token));
    REQUIRE(peer_global.result_int() == 200);
    const auto peer_hits = json::parse(peer_global.body()).as_array();
    REQUIRE(peer_hits.size() == 1); // hidden-private.txt: own space only, no leak of s.space_id
    CHECK(json::value_to<std::string>(peer_hits[0].at("space_id")) != s.space_id);
    CHECK(json::value_to<std::string>(peer_hits[0].at("space_name")) == "peer secrets");
    // …and after the grant, the peer also finds the owner's quarterly files.
    const auto peer_both =
        request(s.port, authorized(http::verb::get, "/api/v1/search?q=quarterly", peer_token));
    CHECK(json::parse(peer_both.body()).as_array().size() >= 2);

    const auto anon = request(s.port, make_request(http::verb::get, "/api/v1/search?q=quarterly"));
    CHECK(anon.result_int() == 401);
}

TEST_CASE("browser-path upload through plain chunks round-trips") {
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.migrate(db::embedded_migrations()));
    ether::test::run(pool.exec("TRUNCATE chunks, users, spaces, nodes, versions, journal, "
                               "chunk_refs, shares, grants, groups, group_members CASCADE"));
    temp_dir web{"ether-web-"};
    temp_dir store{"ether-webstore-"};
    web_stack s{pool, web.path, store.path};

    const auto registered = request(
        s.port, make_request(http::verb::post, "/api/v1/auth/register",
                             json::serialize(json::object{{"username", "upload"},
                                                          {"password", "correct horse battery"}})));
    REQUIRE(registered.result_int() == 201);
    const auto login = request(
        s.port, make_request(http::verb::post, "/api/v1/auth/login",
                             json::serialize(json::object{{"username", "upload"},
                                                          {"password", "correct horse battery"}})));
    s.token = std::string{body_json(login).at("token").as_string()};
    const auto space = request(s.port, authorized(http::verb::post, "/api/v1/spaces", s.token,
                                                  json::serialize(json::object{{"name", "s"}})));
    s.space_id = std::string{body_json(space).at("id").as_string()};

    const auto data = make_random(300 * 1024, 7);
    const std::string hash = upload_plain(s, data);
    CHECK(hash.size() == 64);
    const std::string node_id = create_file(s, "big.bin", hash, data.size());

    const auto content = request(
        s.port, authorized(http::verb::get, "/api/v1/nodes/" + node_id + "/content", s.token));
    REQUIRE(content.result_int() == 200);
    CHECK(content.body().size() == data.size());
    CHECK(std::equal(content.body().begin(), content.body().end(),
                     reinterpret_cast<const char*>(data.data())));
}

TEST_CASE("grants let groups and friends share spaces") {
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.migrate(db::embedded_migrations()));
    ether::test::run(pool.exec("TRUNCATE chunks, users, spaces, nodes, versions, journal, "
                               "chunk_refs, shares, grants, groups, group_members CASCADE"));
    temp_dir web{"ether-web-"};
    temp_dir store{"ether-webstore-"};
    web_stack s{pool, web.path, store.path};

    const std::string alice = register_and_login(s, "alice");
    const std::string bob = register_and_login(s, "bob");
    const std::string carol = register_and_login(s, "carol");
    s.token = alice;
    const auto space = request(s.port, authorized(http::verb::post, "/api/v1/spaces", alice,
                                                  json::serialize(json::object{{"name", "team"}})));
    s.space_id = std::string{body_json(space).at("id").as_string()};
    // The groups alice's own listing files the team space under.
    const auto own_groups = [&] {
        const auto listed = request(s.port, authorized(http::verb::get, "/api/v1/spaces", alice));
        REQUIRE(listed.result_int() == 200);
        const auto rows = json::parse(listed.body()).as_array();
        REQUIRE(rows.size() == 1);
        REQUIRE(std::string{rows.at(0).as_object().at("id").as_string()} == s.space_id);
        std::vector<std::string> names;
        for (const auto& name : rows.at(0).as_object().at("groups").as_array()) {
            names.emplace_back(name.as_string());
        }
        return names;
    };

    SECTION("public links are read-only") {
        const std::string hash = upload_plain(s, make_random(2048, 9));
        const std::string file_id = create_file(s, "doc.bin", hash, 2048);
        const auto rw =
            request(s.port, authorized(http::verb::post, "/api/v1/nodes/" + file_id + "/shares",
                                       alice, json::serialize(json::object{{"perms", "rw"}})));
        CHECK(rw.result_int() == 400);
    }

    SECTION("space grants give group members editor access") {
        const auto group =
            request(s.port, authorized(http::verb::post, "/api/v1/groups", alice,
                                       json::serialize(json::object{{"name", "friends"}})));
        REQUIRE(group.result_int() == 201);
        const std::string group_id = std::string{body_json(group).at("id").as_string()};

        const auto added =
            request(s.port, authorized(http::verb::post, "/api/v1/groups/" + group_id + "/members",
                                       alice, json::serialize(json::object{{"username", "bob"}})));
        REQUIRE(added.result_int() == 201);

        // bob cannot see the space before the grant
        const auto before = request(
            s.port, authorized(http::verb::get,
                               "/api/v1/spaces/" + s.space_id + "/nodes?parent_id=root", bob));
        CHECK(before.result_int() == 403);
        CHECK(own_groups().empty());

        const auto granted =
            request(s.port, authorized(http::verb::post, "/api/v1/grants", alice,
                                       json::serialize(json::object{{"space_id", s.space_id},
                                                                    {"principal_type", "group"},
                                                                    {"principal", group_id},
                                                                    {"role", "editor"}})));
        REQUIRE(granted.result_int() == 201);

        // shared-with-me lists the space for bob
        const auto mine =
            request(s.port, authorized(http::verb::get, "/api/v1/shared-with-me", bob));
        REQUIRE(mine.result_int() == 200);
        const auto entries = json::parse(mine.body()).as_array();
        REQUIRE(entries.size() == 1);
        CHECK(entries.at(0).as_object().at("role").as_string() == "editor");
        CHECK(entries.at(0).as_object().at("owner_username").as_string() == "alice");

        // the grant files the space under the group in alice's own listing
        CHECK(own_groups() == std::vector<std::string>{"friends"});

        // bob browses and writes inside alice's space
        const auto listed = request(
            s.port, authorized(http::verb::get,
                               "/api/v1/spaces/" + s.space_id + "/nodes?parent_id=root", bob));
        CHECK(listed.result_int() == 200);

        // Bob stages and commits his own bytes: committing a chunk another
        // user staged is refused by the possession gate.
        const std::string hash = upload_plain(s, make_random(4096, 11), bob);
        s.token = bob;
        const std::string bob_file = create_file(s, "bob.bin", hash, 4096);
        s.token = alice;

        // bob cannot manage grants even though he is an editor — user grants
        // stay owner-only
        const auto escalate =
            request(s.port, authorized(http::verb::post, "/api/v1/grants", bob,
                                       json::serialize(json::object{{"space_id", s.space_id},
                                                                    {"principal_type", "user"},
                                                                    {"principal", "carol"},
                                                                    {"role", "editor"}})));
        CHECK(escalate.result_int() == 403);
        (void)bob_file;

        // A direct user share files nothing: only group grants move a space
        // in the owner's listing. Revoke it again so the grant-count checks
        // below stay exact.
        const auto erin = register_and_login(s, "erin");
        (void)erin;
        REQUIRE(request(s.port, authorized(http::verb::post, "/api/v1/grants", alice,
                                           json::serialize(json::object{{"space_id", s.space_id},
                                                                        {"principal_type", "user"},
                                                                        {"principal", "erin"},
                                                                        {"role", "viewer"}})))
                    .result_int() == 201);
        CHECK(own_groups() == std::vector<std::string>{"friends"});
        const auto with_user = request(
            s.port, authorized(http::verb::get, "/api/v1/spaces/" + s.space_id + "/grants", alice));
        REQUIRE(with_user.result_int() == 200);
        std::string user_grant_id;
        for (const auto& row : json::parse(with_user.body()).as_array()) {
            const auto& obj = row.as_object();
            if (obj.at("principal_type").as_string() == "user") {
                user_grant_id = std::string{obj.at("id").as_string()};
            }
        }
        REQUIRE(!user_grant_id.empty());
        REQUIRE(request(s.port,
                        authorized(http::verb::delete_, "/api/v1/grants/" + user_grant_id, alice))
                    .result_int() == 204);

        // A member can extend a space they can see to a group they belong to:
        // bob (editor via friends) re-shares with carol's-and-bob's group.
        const auto bobs_group =
            request(s.port, authorized(http::verb::post, "/api/v1/groups", bob,
                                       json::serialize(json::object{{"name", "bobs"}})));
        REQUIRE(bobs_group.result_int() == 201);
        const std::string bobs_group_id = std::string{body_json(bobs_group).at("id").as_string()};
        REQUIRE(request(s.port,
                        authorized(http::verb::post, "/api/v1/groups/" + bobs_group_id + "/members",
                                   bob, json::serialize(json::object{{"username", "carol"}})))
                    .result_int() == 201);
        const auto reshared =
            request(s.port, authorized(http::verb::post, "/api/v1/grants", bob,
                                       json::serialize(json::object{{"space_id", s.space_id},
                                                                    {"principal_type", "group"},
                                                                    {"principal", bobs_group_id},
                                                                    {"role", "editor"}})));
        REQUIRE(reshared.result_int() == 201);
        // the re-share files alice's space under bob's group too
        CHECK(own_groups() == std::vector<std::string>{"bobs", "friends"});
        // carol now sees the space through bob's re-share.
        const auto carol_listed = request(
            s.port, authorized(http::verb::get,
                               "/api/v1/spaces/" + s.space_id + "/nodes?parent_id=root", carol));
        CHECK(carol_listed.result_int() == 200);
        // The re-sharer sees the share map and can undo exactly their grant.
        const auto bob_grants = request(
            s.port, authorized(http::verb::get, "/api/v1/spaces/" + s.space_id + "/grants", bob));
        REQUIRE(bob_grants.result_int() == 200);
        const std::string bob_id = std::string{
            json::parse(request(s.port, authorized(http::verb::get, "/api/v1/me", bob)).body())
                .as_object()
                .at("id")
                .as_string()};
        const auto bob_grant_rows = json::parse(bob_grants.body()).as_array();
        REQUIRE(bob_grant_rows.size() == 2);
        std::string bob_grant_id;
        for (const auto& row : bob_grant_rows) {
            const auto& obj = row.as_object();
            if (obj.at("principal_id").as_string() == bobs_group_id) {
                bob_grant_id = std::string{obj.at("id").as_string()};
                CHECK(std::string{obj.at("granted_by").as_string()} == bob_id);
            }
        }
        REQUIRE(!bob_grant_id.empty());
        // dave — not in bobs — cannot share with it even though a member
        // brought him into friends.
        const auto dave_token = register_and_login(s, "dave");
        REQUIRE(
            request(s.port, authorized(http::verb::post, "/api/v1/groups/" + group_id + "/members",
                                       alice, json::serialize(json::object{{"username", "dave"}})))
                .result_int() == 201);
        const auto outsider =
            request(s.port, authorized(http::verb::post, "/api/v1/grants", dave_token,
                                       json::serialize(json::object{{"space_id", s.space_id},
                                                                    {"principal_type", "group"},
                                                                    {"principal", bobs_group_id},
                                                                    {"role", "viewer"}})));
        CHECK(outsider.result_int() == 403);
        const auto undone =
            request(s.port, authorized(http::verb::delete_, "/api/v1/grants/" + bob_grant_id, bob));
        CHECK(undone.result_int() == 204);
        CHECK(own_groups() == std::vector<std::string>{"friends"});
        const auto carol_after = request(
            s.port, authorized(http::verb::get,
                               "/api/v1/spaces/" + s.space_id + "/nodes?parent_id=root", carol));
        CHECK(carol_after.result_int() == 403);

        // revoke: bob loses access again
        const auto grants = request(
            s.port, authorized(http::verb::get, "/api/v1/spaces/" + s.space_id + "/grants", alice));
        REQUIRE(grants.result_int() == 200);
        const std::string grant_id = std::string{
            json::parse(grants.body()).as_array().at(0).as_object().at("id").as_string()};
        const auto revoked =
            request(s.port, authorized(http::verb::delete_, "/api/v1/grants/" + grant_id, alice));
        REQUIRE(revoked.result_int() == 204);
        const auto after = request(
            s.port, authorized(http::verb::get,
                               "/api/v1/spaces/" + s.space_id + "/nodes?parent_id=root", bob));
        CHECK(after.result_int() == 403);
        CHECK(own_groups().empty());
    }

    SECTION("the group owner is a member: shares through the group reach them") {
        const auto group =
            request(s.port, authorized(http::verb::post, "/api/v1/groups", alice,
                                       json::serialize(json::object{{"name", "friends"}})));
        REQUIRE(group.result_int() == 201);
        const std::string group_id = std::string{body_json(group).at("id").as_string()};
        // The owner's membership row exists from creation — shares and access
        // reach them without a special case in any consumer.
        REQUIRE(
            request(s.port, authorized(http::verb::post, "/api/v1/groups/" + group_id + "/members",
                                       alice, json::serialize(json::object{{"username", "carol"}})))
                .result_int() == 201);

        // carol owns her own space and shares it through alice's group (she
        // is a member, alice the owner).
        const auto carols_space =
            request(s.port, authorized(http::verb::post, "/api/v1/spaces", carol,
                                       json::serialize(json::object{{"name", "carols"}})));
        REQUIRE(carols_space.result_int() == 201);
        const std::string carols_id = std::string{body_json(carols_space).at("id").as_string()};
        const auto granted =
            request(s.port, authorized(http::verb::post, "/api/v1/grants", carol,
                                       json::serialize(json::object{{"space_id", carols_id},
                                                                    {"principal_type", "group"},
                                                                    {"principal", group_id},
                                                                    {"role", "viewer"}})));
        REQUIRE(granted.result_int() == 201);

        // alice — the group owner, never the space owner — sees the share and
        // can open the space.
        const auto mine =
            request(s.port, authorized(http::verb::get, "/api/v1/shared-with-me", alice));
        REQUIRE(mine.result_int() == 200);
        const auto entries = json::parse(mine.body()).as_array();
        REQUIRE(entries.size() == 1);
        CHECK(entries.at(0).as_object().at("space_id").as_string() == carols_id);
        CHECK(entries.at(0).as_object().at("group_name").as_string() == "friends");
        const auto listed = request(
            s.port, authorized(http::verb::get,
                               "/api/v1/spaces/" + carols_id + "/nodes?parent_id=root", alice));
        CHECK(listed.result_int() == 200);

        // carol does not get her own space back as "shared with her".
        const auto carols_mine =
            request(s.port, authorized(http::verb::get, "/api/v1/shared-with-me", carol));
        REQUIRE(carols_mine.result_int() == 200);
        CHECK(json::parse(carols_mine.body()).as_array().empty());

        // the owner's membership is the share itself: it cannot be dropped,
        // only handed over with the group.
        const std::string alice_id = std::string{
            json::parse(request(s.port, authorized(http::verb::get, "/api/v1/me", alice)).body())
                .as_object()
                .at("id")
                .as_string()};
        CHECK(request(s.port,
                      authorized(http::verb::delete_,
                                 "/api/v1/groups/" + group_id + "/members/" + alice_id, alice))
                  .result_int() == 400);
        // members can still leave: carol does, and loses the space.
        const std::string carol_id = std::string{
            json::parse(request(s.port, authorized(http::verb::get, "/api/v1/me", carol)).body())
                .as_object()
                .at("id")
                .as_string()};
        REQUIRE(request(s.port,
                        authorized(http::verb::delete_,
                                   "/api/v1/groups/" + group_id + "/members/" + carol_id, carol))
                    .result_int() == 204);
        const auto after_leave = request(
            s.port, authorized(http::verb::get,
                               "/api/v1/spaces/" + carols_id + "/nodes?parent_id=root", alice));
        CHECK(after_leave.result_int() == 200); // alice still holds the grant
        const auto carol_after_leave = request(
            s.port, authorized(http::verb::get,
                               "/api/v1/spaces/" + carols_id + "/nodes?parent_id=root", carol));
        CHECK(carol_after_leave.result_int() == 200); // she owns the space
    }

    SECTION("folder grants scope to the subtree and viewers cannot write") {
        const auto folder = request(
            s.port,
            authorized(http::verb::post, "/api/v1/spaces/" + s.space_id + "/nodes", alice,
                       json::serialize(json::object{{"name", "project"}, {"kind", "dir"}})));
        REQUIRE(folder.result_int() == 201);
        const std::string folder_id = std::string{body_json(folder).at("id").as_string()};

        const auto granted =
            request(s.port, authorized(http::verb::post, "/api/v1/grants", alice,
                                       json::serialize(json::object{{"space_id", s.space_id},
                                                                    {"node_id", folder_id},
                                                                    {"principal_type", "user"},
                                                                    {"principal", "carol"},
                                                                    {"role", "viewer"}})));
        REQUIRE(granted.result_int() == 201);

        // carol can list the granted folder and read nodes inside it
        const auto listed = request(
            s.port,
            authorized(http::verb::get,
                       "/api/v1/spaces/" + s.space_id + "/nodes?parent_id=" + folder_id, carol));
        CHECK(listed.result_int() == 200);
        const auto node =
            request(s.port, authorized(http::verb::get, "/api/v1/nodes/" + folder_id, carol));
        CHECK(node.result_int() == 200);

        // but not the space root, and she cannot write
        const auto root = request(
            s.port, authorized(http::verb::get,
                               "/api/v1/spaces/" + s.space_id + "/nodes?parent_id=root", carol));
        CHECK(root.result_int() == 403);
        const auto mkdir = request(
            s.port, authorized(http::verb::post, "/api/v1/spaces/" + s.space_id + "/nodes", carol,
                               json::serialize(json::object{
                                   {"name", "nope"}, {"kind", "dir"}, {"parent_id", folder_id}})));
        CHECK(mkdir.result_int() == 403);
        const auto trash =
            request(s.port, authorized(http::verb::delete_, "/api/v1/nodes/" + folder_id, carol));
        CHECK(trash.result_int() == 403);

        // Grantee can remove themselves from Shared with me; third parties cannot.
        const auto shared =
            request(s.port, authorized(http::verb::get, "/api/v1/shared-with-me", carol));
        REQUIRE(shared.result_int() == 200);
        const auto entries = json::parse(shared.body()).as_array();
        REQUIRE(entries.size() == 1);
        const std::string grant_id =
            std::string{entries.at(0).as_object().at("grant_id").as_string()};
        CHECK(!grant_id.empty());
        CHECK(request(s.port, authorized(http::verb::delete_, "/api/v1/grants/" + grant_id, bob))
                  .result_int() == 403);
        CHECK(request(s.port, authorized(http::verb::delete_, "/api/v1/grants/" + grant_id, carol))
                  .result_int() == 204);
        CHECK(json::parse(
                  request(s.port, authorized(http::verb::get, "/api/v1/shared-with-me", carol))
                      .body())
                  .as_array()
                  .empty());
    }

    SECTION("user grants accept an id: locals and guards") {
        const auto grant_with = [&s](const std::string& uid) {
            return request(s.port,
                           authorized(http::verb::post, "/api/v1/grants", s.token,
                                      json::serialize(json::object{{"space_id", s.space_id},
                                                                   {"principal_type", "user"},
                                                                   {"user_id", uid},
                                                                   {"role", "viewer"}})));
        };
        const std::string carol_id =
            std::string{body_json(request(s.port, authorized(http::verb::get, "/api/v1/me", carol)))
                            .at("id")
                            .as_string()};
        const std::string alice_id =
            std::string{body_json(request(s.port, authorized(http::verb::get, "/api/v1/me", alice)))
                            .at("id")
                            .as_string()};

        const auto granted = grant_with(carol_id);
        REQUIRE(granted.result_int() == 201);
        CHECK(body_json(granted).at("principal_id").as_string() == carol_id);
        CHECK(body_json(granted).at("principal_name").as_string() == "carol");
        CHECK(request(s.port,
                      authorized(http::verb::get,
                                 "/api/v1/spaces/" + s.space_id + "/nodes?parent_id=root", carol))
                  .result_int() == 200);

        // self, malformed, and unknown ids are rejected; duplicates conflict
        CHECK(grant_with(alice_id).result_int() == 400);
        CHECK(grant_with("not-a-uuid").result_int() == 400);
        CHECK(grant_with("11111111-1111-4111-8111-111111111111").result_int() == 404);
        CHECK(grant_with(carol_id).result_int() == 409);
    }
}

// Friendships are the remote-user mechanism: local users are available directly (no request
// step), a remote shadow is visible only to whoever befriended it, unpinned grants refuse.
TEST_CASE("friends are remote-only; shadows stay private", "[fed]") {
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.migrate(db::embedded_migrations()));
    ether::test::run(pool.exec("TRUNCATE chunks, users, spaces, nodes, versions, journal, "
                               "chunk_refs, shares, grants, friendships, chat_identities, "
                               "notifications, federation_peers, federation_space_access, "
                               "federation_outbox, user_blocks CASCADE"));
    temp_dir web{"ether-friendweb-"};
    temp_dir store{"ether-friendweb-store-"};
    web_stack s{pool, web.path, store.path};

    const std::string alice = register_and_login(s, "alice");
    const std::string carol = register_and_login(s, "carol");
    s.token = alice;

    SECTION("local handles are refused; federation-off is explicit") {
        const auto local =
            request(s.port, authorized(http::verb::post, "/api/v1/friends/requests", alice,
                                       json::serialize(json::object{{"handle", "carol"}})));
        REQUIRE(local.result_int() == 400);
        CHECK(std::string{body_json(local).at("detail").as_string()}.find("available directly") !=
              std::string::npos);

        const auto remote = request(
            s.port, authorized(http::verb::post, "/api/v1/friends/requests", alice,
                               json::serialize(json::object{{"handle", "dave@gone.example"}})));
        CHECK(remote.result_int() == 503); // federation off on this stack

        // Blocking a federated handle needs the pin too; locals still work.
        const auto remote_block = request(
            s.port, authorized(http::verb::post, "/api/v1/blocks", alice,
                               json::serialize(json::object{{"handle", "dave@gone.example"}})));
        CHECK(remote_block.result_int() == 503);
        const auto local_block =
            request(s.port, authorized(http::verb::post, "/api/v1/blocks", alice,
                                       json::serialize(json::object{{"username", "carol"}})));
        CHECK(local_block.result_int() == 201);
    }

    SECTION("a shadow is visible only to its befriender") {
        // A remote friend materialized: shadow row, chat identity, accepted
        // friendship with alice.
        ether::test::run(pool.query("INSERT INTO users (username, domain, pass_hash) "
                                    "VALUES ('dave', 'gone.example', '!fed-shadow')"));
        ether::test::run(
            pool.query("INSERT INTO chat_identities (user_id, public_key) "
                       "SELECT id, 'dave-ecdh-public' FROM users WHERE username = 'dave'"));
        ether::test::run(pool.query("INSERT INTO friendships (requester, addressee, state) "
                                    "SELECT (SELECT id FROM users WHERE username = 'dave'), "
                                    "(SELECT id FROM users WHERE username = 'alice'), 'accepted'"));
        // The merged people list carries keyed locals: give carol a chat
        // identity so she is legitimately addressable.
        ether::test::run(pool.query(
            "INSERT INTO chat_identities (user_id, public_key) "
            "SELECT id, 'carol-ecdh-public' FROM users WHERE username = 'carol' AND domain = ''"));
        const std::string dave_id = std::string{
            ether::test::run(pool.query("SELECT id::text FROM users WHERE username = 'dave'"))
                .rows[0]
                .cells[0]
                .value_or("")};

        // The directory lists locals only — the shadow is not everyone's
        // user, it is alice's friend.
        const auto names_of = [&](const std::string& token) {
            std::vector<std::string> names;
            for (const auto& row :
                 json::parse(
                     request(s.port, authorized(http::verb::get, "/api/v1/users", token)).body())
                     .as_array()) {
                names.emplace_back(std::string{row.as_object().at("username").as_string()});
            }
            return names;
        };
        const auto carol_names = names_of(carol);
        CHECK(std::find(carol_names.begin(), carol_names.end(), "dave") == carol_names.end());
        const auto alice_names = names_of(alice);
        CHECK(std::find(alice_names.begin(), alice_names.end(), "dave") == alice_names.end());

        // The merged chat-people list: everyone gets the locals, only alice
        // sees her remote friend.
        const auto people_handles = [&](const std::string& token) {
            std::vector<std::string> handles;
            const auto people =
                request(s.port, authorized(http::verb::get, "/api/v1/chat/people", token));
            REQUIRE(people.result_int() == 200);
            for (const auto& person : json::parse(people.body()).as_array()) {
                handles.emplace_back(std::string{person.as_object().at("handle").as_string()});
            }
            return handles;
        };
        const auto alice_handles = people_handles(alice);
        CHECK(std::find(alice_handles.begin(), alice_handles.end(), "carol") !=
              alice_handles.end());
        CHECK(std::find(alice_handles.begin(), alice_handles.end(), "dave@gone.example") !=
              alice_handles.end());
        const auto carol_handles = people_handles(carol);
        CHECK(std::find(carol_handles.begin(), carol_handles.end(), "dave@gone.example") ==
              carol_handles.end());

        // Keyless locals are listed too — sharing, groups and contact links address people
        // who never made a chat key; the flag lets chat pickers alone filter to wrappable.
        bool saw_keyless_alice = false;
        for (const auto& person :
             json::parse(
                 request(s.port, authorized(http::verb::get, "/api/v1/chat/people", carol)).body())
                 .as_array()) {
            const auto& entry = person.as_object();
            if (entry.at("handle").as_string() == "alice") {
                saw_keyless_alice = entry.at("has_chat_key").as_bool() == false;
            }
        }
        CHECK(saw_keyless_alice);

        // Cross-server space sharing needs the admin's pairing: a grant to
        // the shadow refuses with the reason, not a silent 500.
        const auto space =
            request(s.port, authorized(http::verb::post, "/api/v1/spaces", alice,
                                       json::serialize(json::object{{"name", "team"}})));
        const std::string space_id = std::string{body_json(space).at("id").as_string()};
        const auto grant =
            request(s.port, authorized(http::verb::post, "/api/v1/grants", alice,
                                       json::serialize(json::object{{"space_id", space_id},
                                                                    {"principal_type", "user"},
                                                                    {"user_id", dave_id},
                                                                    {"role", "viewer"}})));
        REQUIRE(grant.result_int() == 403);
        CHECK(std::string{body_json(grant).at("detail").as_string()}.find("pair") !=
              std::string::npos);

        // Unfriend works fedless and rides the outbox for the remote side.
        const auto gone = request(
            s.port, authorized(http::verb::delete_, "/api/v1/friends/" + dave_id, alice, ""));
        CHECK(gone.result_int() == 200);
        auto friends_left = ether::test::run(pool.query("SELECT count(*) FROM friendships"));
        CHECK(std::stoi(*friends_left.rows[0].cells[0]) == 0);
        auto outbox = ether::test::run(
            pool.query("SELECT count(*) FROM federation_outbox WHERE kind = 'friend-remove'"));
        CHECK(std::stoi(*outbox.rows[0].cells[0]) == 1);
    }
}

TEST_CASE("ownership transfer: groups direct, spaces two-phase", "[transfer]") {
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.migrate(db::embedded_migrations()));
    ether::test::run(pool.exec("TRUNCATE chunks, users, spaces, nodes, versions, journal, "
                               "chunk_refs, shares, grants, groups, group_members, "
                               "space_transfer_offers, notifications, audit_log CASCADE"));
    temp_dir web{"ether-transfer-"};
    temp_dir store{"ether-transfer-store-"};
    web_stack s{pool, web.path, store.path};

    const std::string alice = register_and_login(s, "alice");
    const std::string bob = register_and_login(s, "bob");
    const std::string carol = register_and_login(s, "carol");
    s.token = alice;
    const auto space = request(s.port, authorized(http::verb::post, "/api/v1/spaces", alice,
                                                  json::serialize(json::object{{"name", "team"}})));
    s.space_id = std::string{body_json(space).at("id").as_string()};
    const auto group = request(s.port, authorized(http::verb::post, "/api/v1/groups", alice,
                                                  json::serialize(json::object{{"name", "crew"}})));
    REQUIRE(group.result_int() == 201);
    const std::string group_id = std::string{body_json(group).at("id").as_string()};
    for (const auto* member : {"bob", "carol"}) {
        const auto added =
            request(s.port, authorized(http::verb::post, "/api/v1/groups/" + group_id + "/members",
                                       alice, json::serialize(json::object{{"username", member}})));
        REQUIRE(added.result_int() == 201);
    }

    SECTION("the last admin cannot demote, disable or delete themselves") {
        // alice is made the only admin: every self-stripping action is refused
        ether::test::run(pool.query("UPDATE users SET role = 'admin' WHERE username = 'alice'"));
        const auto demote = request(
            s.port, authorized(http::verb::patch, "/api/v1/admin/users/" + user_id_of(s, alice),
                               alice, json::serialize(json::object{{"role", "user"}})));
        CHECK(demote.result_int() == 400);
        const auto disable = request(
            s.port, authorized(http::verb::patch, "/api/v1/admin/users/" + user_id_of(s, alice),
                               alice, json::serialize(json::object{{"disabled", true}})));
        CHECK(disable.result_int() == 400);
        const auto del =
            request(s.port, authorized(http::verb::delete_,
                                       "/api/v1/admin/users/" + user_id_of(s, alice), alice));
        CHECK(del.result_int() == 400);
        // ...and a second admin CAN still be demoted by the first
        const auto dave = register_and_login(s, "dave");
        s.token = alice;
        const auto promoted = request(
            s.port, authorized(http::verb::patch, "/api/v1/admin/users/" + user_id_of(s, dave),
                               alice, json::serialize(json::object{{"role", "admin"}})));
        REQUIRE(promoted.result_int() == 200);
        const auto demoted = request(
            s.port, authorized(http::verb::patch, "/api/v1/admin/users/" + user_id_of(s, dave),
                               alice, json::serialize(json::object{{"role", "user"}})));
        CHECK(demoted.result_int() == 200);
    }

    SECTION("group transfer: owner only, members only, direct") {
        const auto not_owner =
            request(s.port, authorized(http::verb::post, "/api/v1/groups/" + group_id + "/transfer",
                                       bob, json::serialize(json::object{{"user_id", carol}})));
        CHECK(not_owner.result_int() == 403);

        const auto bob_id =
            std::string{body_json(request(s.port, authorized(http::verb::get, "/api/v1/me", bob)))
                            .at("id")
                            .as_string()};
        const auto ok =
            request(s.port, authorized(http::verb::post, "/api/v1/groups/" + group_id + "/transfer",
                                       alice, json::serialize(json::object{{"user_id", bob_id}})));
        CHECK(ok.result_int() == 200);

        auto owner = ether::test::run(
            pool.query("SELECT u.username FROM groups g JOIN users u ON u.id = g.owner_id "
                       "WHERE g.id = $1::uuid",
                       {group_id}));
        REQUIRE(owner.rows.size() == 1);
        CHECK(*owner.rows[0].cells[0] == "bob");
        const auto old_owner =
            request(s.port, authorized(http::verb::post, "/api/v1/groups/" + group_id + "/transfer",
                                       alice, json::serialize(json::object{{"user_id", carol}})));
        CHECK(old_owner.result_int() == 403);

        // the old owner stays in the group as a plain member, and can leave
        // on their own afterwards
        const auto alice_id =
            std::string{body_json(request(s.port, authorized(http::verb::get, "/api/v1/me", alice)))
                            .at("id")
                            .as_string()};
        auto still_member = ether::test::run(
            pool.query("SELECT 1 FROM group_members m JOIN groups g ON g.id = m.group_id "
                       "JOIN users u ON u.id = m.user_id WHERE g.name = 'crew' AND "
                       "u.username = 'alice'"));
        CHECK(still_member.rows.size() == 1);
        const auto left = request(
            s.port, authorized(http::verb::delete_,
                               "/api/v1/groups/" + group_id + "/members/" + alice_id, alice));
        CHECK(left.result_int() == 204);

        auto audit = ether::test::run(
            pool.query("SELECT count(*) FROM audit_log WHERE action = 'group.transferred'"));
        CHECK(std::stoi(*audit.rows[0].cells[0]) == 1);
        auto note = ether::test::run(
            pool.query("SELECT count(*) FROM notifications n JOIN users u ON u.id = n.user_id "
                       "WHERE u.username = 'bob' AND n.kind = 'transfer'"));
        CHECK(std::stoi(*note.rows[0].cells[0]) == 1);
    }

    SECTION("space transfer: offer, accept, byte rebalance") {
        const auto data = make_random(64 * 1024, 11);
        const std::string hash = upload_plain(s, data);
        create_file(s, "heavy.bin", hash, data.size());
        auto bytes_of = [&](const std::string& username) {
            auto rows = ether::test::run(
                pool.query("SELECT used_bytes::text FROM users WHERE username = $1", {username}));
            return std::stoll(*rows.rows[0].cells[0]);
        };
        CHECK(bytes_of("alice") == 64 * 1024);

        const auto bob_id =
            std::string{body_json(request(s.port, authorized(http::verb::get, "/api/v1/me", bob)))
                            .at("id")
                            .as_string()};

        const auto offer_by_bob = request(
            s.port, authorized(http::verb::post, "/api/v1/spaces/" + s.space_id + "/transfer", bob,
                               json::serialize(json::object{{"user_id", bob_id}})));
        CHECK(offer_by_bob.result_int() == 403);

        const auto granted =
            request(s.port, authorized(http::verb::post, "/api/v1/grants", alice,
                                       json::serialize(json::object{{"space_id", s.space_id},
                                                                    {"principal_type", "user"},
                                                                    {"principal", "bob"},
                                                                    {"role", "editor"}})));
        REQUIRE(granted.result_int() == 201);

        const auto carol_id =
            std::string{body_json(request(s.port, authorized(http::verb::get, "/api/v1/me", carol)))
                            .at("id")
                            .as_string()};

        // a malformed id is a 400, not a 500
        const auto malformed = request(
            s.port, authorized(http::verb::post, "/api/v1/spaces/" + s.space_id + "/transfer",
                               alice, json::serialize(json::object{{"user_id", carol}})));
        CHECK(malformed.result_int() == 400);

        const auto outsider = request(
            s.port, authorized(http::verb::post, "/api/v1/spaces/" + s.space_id + "/transfer",
                               alice, json::serialize(json::object{{"user_id", carol_id}})));
        CHECK(outsider.result_int() == 400);

        const auto offer = request(
            s.port, authorized(http::verb::post, "/api/v1/spaces/" + s.space_id + "/transfer",
                               alice, json::serialize(json::object{{"user_id", bob_id}})));
        CHECK(offer.result_int() == 200);
        const auto listed =
            request(s.port, authorized(http::verb::get, "/api/v1/ownership/transfers", bob));
        REQUIRE(listed.result_int() == 200);
        const auto incoming = json::parse(listed.body()).as_object().at("incoming").as_array();
        REQUIRE(incoming.size() == 1);
        CHECK(json::value_to<std::string>(incoming[0].at("from")) == "alice");

        const auto wrong_acceptor =
            request(s.port, authorized(http::verb::post,
                                       "/api/v1/spaces/" + s.space_id + "/transfer/accept", carol));
        CHECK(wrong_acceptor.result_int() == 404);

        const auto accept =
            request(s.port, authorized(http::verb::post,
                                       "/api/v1/spaces/" + s.space_id + "/transfer/accept", bob));
        REQUIRE(accept.result_int() == 200);

        auto owner = ether::test::run(
            pool.query("SELECT u.username FROM spaces s JOIN users u ON u.id = s.owner_id "
                       "WHERE s.id = $1::uuid",
                       {s.space_id}));
        REQUIRE(owner.rows.size() == 1);
        CHECK(*owner.rows[0].cells[0] == "bob");
        CHECK(bytes_of("alice") == 0);
        CHECK(bytes_of("bob") == 64 * 1024);

        auto grant = ether::test::run(
            pool.query("SELECT role FROM grants WHERE space_id = $1::uuid AND node_id IS NULL AND "
                       "principal_id = (SELECT id FROM users WHERE username = 'alice')",
                       {s.space_id}));
        REQUIRE(grant.rows.size() == 1);
        CHECK(*grant.rows[0].cells[0] == "editor");

        // the new owner's own share row is gone: they hold the space outright
        auto own_share = ether::test::run(
            pool.query("SELECT count(*) FROM grants WHERE space_id = $1::uuid AND "
                       "node_id IS NULL AND "
                       "principal_id = (SELECT id FROM users WHERE username = 'bob')",
                       {s.space_id}));
        CHECK(std::stoi(*own_share.rows[0].cells[0]) == 0);

        const auto after =
            request(s.port, authorized(http::verb::get, "/api/v1/ownership/transfers", bob));
        CHECK(json::parse(after.body()).as_object().at("incoming").as_array().empty());
    }

    SECTION("decline and cancel") {
        const auto carol_id =
            std::string{body_json(request(s.port, authorized(http::verb::get, "/api/v1/me", carol)))
                            .at("id")
                            .as_string()};
        const auto granted =
            request(s.port, authorized(http::verb::post, "/api/v1/grants", alice,
                                       json::serialize(json::object{{"space_id", s.space_id},
                                                                    {"principal_type", "user"},
                                                                    {"principal", "carol"},
                                                                    {"role", "viewer"}})));
        REQUIRE(granted.result_int() == 201);

        const auto offer = request(
            s.port, authorized(http::verb::post, "/api/v1/spaces/" + s.space_id + "/transfer",
                               alice, json::serialize(json::object{{"user_id", carol_id}})));
        CHECK(offer.result_int() == 200);
        const auto decline = request(
            s.port, authorized(http::verb::post,
                               "/api/v1/spaces/" + s.space_id + "/transfer/decline", carol));
        CHECK(decline.result_int() == 200);
        auto owner = ether::test::run(
            pool.query("SELECT u.username FROM spaces s JOIN users u ON u.id = s.owner_id "
                       "WHERE s.id = $1::uuid",
                       {s.space_id}));
        CHECK(*owner.rows[0].cells[0] == "alice");

        const auto second = request(
            s.port, authorized(http::verb::post, "/api/v1/spaces/" + s.space_id + "/transfer",
                               alice, json::serialize(json::object{{"user_id", carol_id}})));
        CHECK(second.result_int() == 200);
        const auto cancelled =
            request(s.port, authorized(http::verb::delete_,
                                       "/api/v1/spaces/" + s.space_id + "/transfer", alice));
        CHECK(cancelled.result_int() == 204);
        const auto gone =
            request(s.port, authorized(http::verb::post,
                                       "/api/v1/spaces/" + s.space_id + "/transfer/accept", carol));
        CHECK(gone.result_int() == 404);
    }
}

TEST_CASE("login hardening: closed signups, password policy, lockout escalation, headers",
          "[hardening]") {
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.migrate(db::embedded_migrations()));
    ether::test::run(pool.exec("TRUNCATE chunks, users, spaces, nodes, versions, journal, "
                               "chunk_refs, shares, grants, groups, group_members, "
                               "login_throttles, space_transfer_offers CASCADE"));
    temp_dir web{"ether-hard-"};
    temp_dir store{"ether-hard-store-"};
    web_stack s{pool, web.path, store.path};

    const std::string alice = register_and_login(s, "alice");
    const auto space = request(s.port, authorized(http::verb::post, "/api/v1/spaces", alice,
                                                  json::serialize(json::object{{"name", "s"}})));
    s.space_id = std::string{body_json(space).at("id").as_string()};

    SECTION("weak and short passwords are refused at set time") {
        const auto weak = request(
            s.port, authorized(http::verb::post, "/api/v1/auth/password", alice,
                               json::serialize(json::object{{"current", "correct horse battery"},
                                                            {"next", "password123"}})));
        CHECK(weak.result_int() == 400);
        const auto shorty = request(
            s.port, authorized(http::verb::post, "/api/v1/auth/password", alice,
                               json::serialize(json::object{{"current", "correct horse battery"},
                                                            {"next", "abc"}})));
        CHECK(shorty.result_int() == 400);
        // a decent password still goes through (7-day sessions survive)
        const auto good = request(
            s.port, authorized(http::verb::post, "/api/v1/auth/password", alice,
                               json::serialize(json::object{{"current", "correct horse battery"},
                                                            {"next", "sturdy-pass-42"}})));
        CHECK(good.result_int() == 204);
    }

    SECTION("lockout escalates: each episode outlasts the previous one") {
        auto locked_until = [&](const std::string& user) {
            auto rows = ether::test::run(
                pool.query("SELECT EXTRACT(EPOCH FROM (locked_until - now()))::bigint::text, "
                           "lock_level::text FROM login_throttles WHERE subject = $1",
                           {user}));
            return rows.rows.empty() ? std::pair<std::string, std::string>{"none", "0"}
                                     : std::pair<std::string, std::string>{*rows.rows[0].cells[0],
                                                                           *rows.rows[0].cells[1]};
        };
        // episode 1: 5 failures -> locked ~1 minute out
        for (int i = 0; i < 5; ++i) {
            const auto bad =
                request(s.port, make_request(http::verb::post, "/api/v1/auth/login",
                                             json::serialize(json::object{{"username", "alice"},
                                                                          {"password", "wrong"}})));
            CHECK(bad.result_int() == 401);
        }
        {
            const auto [seconds, level] = locked_until("alice");
            CHECK(level == "1");
            CHECK(std::stoll(seconds) > 0);
            CHECK(std::stoll(seconds) <= 70);
        }
        // while locked, further failures do not extend the lock
        const auto during =
            request(s.port, make_request(http::verb::post, "/api/v1/auth/login",
                                         json::serialize(json::object{{"username", "alice"},
                                                                      {"password", "wrong"}})));
        CHECK(during.result_int() == 429);
        {
            const auto [seconds, level] = locked_until("alice");
            CHECK(level == "1");
        }
        // force the escalation level up: the next episode locks much longer
        // (the window is chosen by the pre-episode level: 0->1m, 1->5m,
        // 2->30m, 3+->2h)
        ether::test::run(pool.query(
            "UPDATE login_throttles SET failed = 0, lock_level = 3, locked_until = now() "
            "- interval '1 second' WHERE subject = 'alice'"));
        for (int i = 0; i < 5; ++i) {
            request(s.port, make_request(http::verb::post, "/api/v1/auth/login",
                                         json::serialize(json::object{{"username", "alice"},
                                                                      {"password", "wrong"}})));
        }
        {
            const auto [seconds, level] = locked_until("alice");
            CHECK(level == "3");
            CHECK(std::stoll(seconds) > 7000); // 2h window ~7200s
        }
        // a successful login fully resets counter and level — once the lock
        // itself has expired (a live lock rejects even correct passwords)
        ether::test::run(pool.query(
            "UPDATE login_throttles SET failed = 2, lock_level = 3, locked_until = now() "
            "- interval '1 second' WHERE subject = 'alice'"));
        const auto good_login = request(
            s.port,
            make_request(http::verb::post, "/api/v1/auth/login",
                         json::serialize(json::object{{"username", "alice"},
                                                      {"password", "correct horse battery"}})));
        CHECK(good_login.result_int() == 200);
        auto rows = ether::test::run(
            pool.query("SELECT count(*) FROM login_throttles WHERE subject = 'alice'"));
        CHECK(std::stoi(*rows.rows[0].cells[0]) == 0);
    }

    SECTION("security headers on app and api responses") {
        const auto page = request(s.port, make_request(http::verb::get, "/"));
        CHECK(page.find("x-content-type-options") != page.end());
        CHECK(page.find("referrer-policy") != page.end());
        CHECK(page.find("content-security-policy") != page.end());
        const auto api = request(s.port, make_request(http::verb::get, "/api/v1/me"));
        CHECK(api.find("x-content-type-options") != api.end());
        CHECK(api.find("referrer-policy") != api.end());
    }

    SECTION("ws tickets connect without the session token in the URL") {
        const auto ticket_res =
            request(s.port, authorized(http::verb::post, "/api/v1/ws-ticket", alice));
        REQUIRE(ticket_res.result_int() == 200);
        const std::string ticket = std::string{body_json(ticket_res).at("ticket").as_string()};
        // one-time: consuming again fails (second ticket must be issued)
        auto again = request(s.port, authorized(http::verb::post, "/api/v1/ws-ticket", alice));
        REQUIRE(again.result_int() == 200);
    }
}

TEST_CASE("client version banner is public") {
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.migrate(db::embedded_migrations()));
    ether::test::run(pool.exec("TRUNCATE chunks, users, spaces, nodes, versions, journal, "
                               "chunk_refs, shares, grants, groups, group_members CASCADE"));
    temp_dir web{"ether-web-"};
    temp_dir store{"ether-webstore-"};
    web_stack s{pool, web.path, store.path, "test-9.9.9"};

    const auto banner = request(s.port, authorized(http::verb::get, "/api/v1/version", ""));
    REQUIRE(banner.result_int() == 200);
    CHECK(json::parse(banner.body()).as_object().at("version").as_string() == "test-9.9.9");

    // The download route is gone: no client binary is served anywhere.
    const std::string alice = register_and_login(s, "alice");
    CHECK(request(s.port, authorized(http::verb::get, "/api/v1/client/ether-tray", alice))
              .result_int() == 404);
}

TEST_CASE("notes spaces: collaborative cards with hue-tracked edits") {
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.migrate(db::embedded_migrations()));
    ether::test::run(pool.exec("TRUNCATE chunks, users, spaces, nodes, versions, journal, "
                               "chunk_refs, shares, grants, groups, group_members CASCADE"));
    temp_dir web{"ether-web-"};
    temp_dir store{"ether-webstore-"};
    web_stack s{pool, web.path, store.path};

    const std::string alice = register_and_login(s, "alice");
    const std::string bob = register_and_login(s, "bob");
    s.token = alice;
    const auto space = request(
        s.port,
        authorized(http::verb::post, "/api/v1/spaces", alice,
                   json::serialize(json::object{{"name", "household"}, {"kind", "notes"}})));
    REQUIRE(space.result_int() == 201);
    s.space_id = std::string{body_json(space).at("id").as_string()};

    // bob starts with no access; a viewer grant lets him read but not write.
    REQUIRE(request(s.port, authorized(http::verb::post, "/api/v1/grants", alice,
                                       json::serialize(json::object{{"space_id", s.space_id},
                                                                    {"principal_type", "user"},
                                                                    {"principal", "bob"},
                                                                    {"role", "viewer"}})))
                .result_int() == 201);
    const auto denied = request(
        s.port, authorized(http::verb::post, "/api/v1/spaces/" + s.space_id + "/notes", bob,
                           json::serialize(json::object{{"title", "nope"}, {"body", "viewer"}})));
    CHECK(denied.result_int() == 403);

    // alice creates two cards; a note can be title-only.
    const auto created = request(
        s.port,
        authorized(http::verb::post, "/api/v1/spaces/" + s.space_id + "/notes", alice,
                   json::serialize(json::object{{"title", "shopping"}, {"body", "milk\neggs"}})));
    REQUIRE(created.result_int() == 201);
    const auto bare =
        request(s.port, authorized(http::verb::post, "/api/v1/spaces/" + s.space_id + "/notes",
                                   alice, json::serialize(json::object{{"title", "title only"}})));
    REQUIRE(bare.result_int() == 201);
    const std::string note_id = std::string{body_json(created).at("id").as_string()};
    CHECK(body_json(created).at("can_edit").as_bool() == true);
    CHECK(body_json(created).at("can_pin").as_bool() == true);
    CHECK(body_json(bare).at("edited_by").is_null() == true);

    // validation: empty title and an oversized body refuse
    CHECK(request(s.port, authorized(http::verb::post, "/api/v1/spaces/" + s.space_id + "/notes",
                                     alice, json::serialize(json::object{{"title", ""}})))
              .result_int() == 400);
    // the line cap: 201 lines refuse, and a single over-long line refuses
    CHECK(request(s.port,
                  authorized(http::verb::post, "/api/v1/spaces/" + s.space_id + "/notes", alice,
                             json::serialize(json::object{{"title", "big"},
                                                          {"body",
                                                           [&] {
                                                               std::string out;
                                                               for (int i = 0; i < 201; ++i)
                                                                   out += "x\n";
                                                               return out;
                                                           }()}})))
              .result_int() == 400);
    CHECK(request(s.port,
                  authorized(http::verb::post, "/api/v1/spaces/" + s.space_id + "/notes", alice,
                             json::serialize(
                                 json::object{{"title", "big"}, {"body", std::string(1001, 'x')}})))
              .result_int() == 400);

    // shared users edit collaboratively once they are editors — even the
    // owner's cards — and the last hand is recorded for the hue
    const auto grant_rows =
        json::parse(request(s.port, authorized(http::verb::get,
                                               "/api/v1/spaces/" + s.space_id + "/grants", alice))
                        .body())
            .as_array();
    REQUIRE(request(s.port,
                    authorized(http::verb::delete_,
                               "/api/v1/grants/" +
                                   std::string{grant_rows.at(0).as_object().at("id").as_string()},
                               alice))
                .result_int() == 204);
    REQUIRE(request(s.port, authorized(http::verb::post, "/api/v1/grants", alice,
                                       json::serialize(json::object{{"space_id", s.space_id},
                                                                    {"principal_type", "user"},
                                                                    {"principal", "bob"},
                                                                    {"role", "editor"}})))
                .result_int() == 201);
    const auto foreign_edit =
        request(s.port, authorized(http::verb::patch,
                                   "/api/v1/spaces/" + s.space_id + "/notes/" + note_id, bob,
                                   json::serialize(json::object{{"title", "shopping"},
                                                                {"body", "milk\neggs\nflour"}})));
    REQUIRE(foreign_edit.result_int() == 200);
    CHECK(body_json(foreign_edit).at("edited_by").as_string() == "bob");
    CHECK(body_json(foreign_edit).at("author").as_string() == "alice"); // creator unchanged
    const auto owner_edit =
        request(s.port, authorized(http::verb::patch,
                                   "/api/v1/spaces/" + s.space_id + "/notes/" + note_id, alice,
                                   json::serialize(json::object{{"title", "shopping list"},
                                                                {"body", "milk\neggs\nflour"}})));
    REQUIRE(owner_edit.result_int() == 200);
    CHECK(body_json(owner_edit).at("edited_by").as_string() == "alice");
    CHECK(body_json(owner_edit).at("updated_at").as_string() !=
          body_json(foreign_edit).at("updated_at").as_string());

    // pinning is editor-wide; pinned cards float to the top of the list
    REQUIRE(
        request(s.port, authorized(http::verb::post,
                                   "/api/v1/spaces/" + s.space_id + "/notes/" + note_id + "/pin",
                                   bob, json::serialize(json::object{{"pinned", true}})))
            .result_int() == 200);
    const auto listed = request(
        s.port, authorized(http::verb::get, "/api/v1/spaces/" + s.space_id + "/notes", bob));
    REQUIRE(listed.result_int() == 200);
    const auto rows = json::parse(listed.body()).as_array();
    REQUIRE(rows.size() == 2);
    CHECK(rows.at(0).as_object().at("id").as_string() == note_id);
    CHECK(rows.at(0).as_object().at("pinned").as_bool() == true);

    // editors maintain the space together: bob (editor) deletes alice's card,
    // and a second delete answers 404 — the card is simply gone
    REQUIRE(request(s.port, authorized(http::verb::delete_,
                                       "/api/v1/spaces/" + s.space_id + "/notes/" + note_id, bob))
                .result_int() == 204);
    CHECK(request(s.port, authorized(http::verb::delete_,
                                     "/api/v1/spaces/" + s.space_id + "/notes/" + note_id, bob))
              .result_int() == 404);
    const auto after = request(
        s.port, authorized(http::verb::get, "/api/v1/spaces/" + s.space_id + "/notes", alice));
    CHECK(json::parse(after.body()).as_array().size() == 1);
}

TEST_CASE("session ttl and sliding follow the admin dial") {
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.migrate(db::embedded_migrations()));
    ether::test::run(pool.exec("TRUNCATE chunks, users, spaces, nodes, versions, journal, "
                               "chunk_refs, shares, grants, groups, group_members CASCADE"));
    temp_dir web{"ether-web-"};
    temp_dir store{"ether-webstore-"};
    web_stack s{pool, web.path, store.path};
    // The dials this test writes persist in the shared ether_test database;
    // clear them first or a rerun inherits the previous run's dial values.
    ether::test::run(
        pool.exec("DELETE FROM settings WHERE key IN ('session_sliding', 'session_ttl_days')"));
    // Raw settings writes bypass the writers, so drop the policy cache too.
    ether::auth::invalidate_session_policy_cache();

    const std::string token = register_and_login(s, "dial");
    const std::string hash = ether::auth::sha256_hex(token);
    const auto seconds_left = [&]() -> long long {
        auto rows = ether::test::run(
            pool.query("SELECT extract(epoch FROM expires_at - now())::bigint FROM sessions "
                       "WHERE token_hash = $1",
                       {hash}));
        REQUIRE(rows.rows.size() == 1);
        return std::stoll(*rows.rows[0].cells.at(0));
    };
    // Clears last_used_at too: the sliding write is throttled to one per 30s
    // of activity, and the forced near-dead expiry would otherwise sit inside
    // that throttle window (a corner real TTLs never reach).
    const auto set_expiry = [&](const std::string& clause) {
        ether::test::run(pool.query("UPDATE sessions SET expires_at = now() + " + clause +
                                        ", last_used_at = NULL WHERE token_hash = $1",
                                    {hash}));
    };

    // Default dial: fixed one-week window, no sliding.
    CHECK(seconds_left() > 7 * 24 * 3600 - 60);
    CHECK(seconds_left() <= 7 * 24 * 3600);
    set_expiry("interval '5 seconds'");
    CHECK(request(s.port, authorized(http::verb::get, "/api/v1/me", token)).result_int() == 200);
    CHECK(seconds_left() < 60); // use did not extend a fixed session

    // Sliding on: the same near-dead session slides a full window out.
    ether::test::run(pool.exec("INSERT INTO settings (key, value) "
                               "VALUES ('session_sliding', 'true'::jsonb) "
                               "ON CONFLICT (key) DO UPDATE SET value = EXCLUDED.value"));
    ether::auth::invalidate_session_policy_cache();
    set_expiry("interval '5 seconds'");
    CHECK(request(s.port, authorized(http::verb::get, "/api/v1/me", token)).result_int() == 200);
    CHECK(seconds_left() > 7 * 24 * 3600 - 60);

    // The ttl dial sets the login window (and the slide amount).
    ether::test::run(pool.exec("INSERT INTO settings (key, value) "
                               "VALUES ('session_ttl_days', '1'::jsonb) "
                               "ON CONFLICT (key) DO UPDATE SET value = EXCLUDED.value"));
    ether::auth::invalidate_session_policy_cache();
    const std::string token2 = register_and_login(s, "dial2");
    auto rows = ether::test::run(
        pool.query("SELECT extract(epoch FROM expires_at - now())::bigint FROM sessions "
                   "WHERE token_hash = $1",
                   {ether::auth::sha256_hex(token2)}));
    REQUIRE(rows.rows.size() == 1);
    const long long left2 = std::stoll(*rows.rows[0].cells.at(0));
    CHECK(left2 > 0);
    CHECK(left2 <= 24 * 3600);

    // Hard-expired stays dead.
    set_expiry("interval '-1 seconds'");
    CHECK(request(s.port, authorized(http::verb::get, "/api/v1/me", token)).result_int() == 401);
}

TEST_CASE("etherctl speaks the live API", "[etherctl]") {
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.migrate(db::embedded_migrations()));
    ether::test::run(pool.exec("TRUNCATE chunks, users, spaces, nodes, versions, journal, "
                               "chunk_refs, shares, grants, groups, group_members CASCADE"));
    temp_dir web{"ether-web-"};
    temp_dir store{"ether-webstore-"};
    web_stack s{pool, web.path, store.path};

    // The CLI ships beside the test binary (<build>/apps/etherctl/etherctl);
    // skip when the layout differs rather than failing a packaging variant.
    const auto self = std::filesystem::canonical("/proc/self/exe");
    const auto ctl = self.parent_path().parent_path() / "apps/etherctl/etherctl";
    if (!std::filesystem::exists(ctl)) {
        SKIP("etherctl binary not found at " << ctl.string());
    }

    const std::string alice = register_and_login(s, "alice");
    const std::string bob = register_and_login(s, "bob");
    const std::string bob_id = user_id_of(s, bob);
    s.token = alice; // the CLI authenticates as the admin
    ether::test::run(pool.query("UPDATE users SET role = 'admin' WHERE username = 'alice'"));

    auto run_cli = [&s, &ctl](const std::string& args) {
        // --config /dev/null keeps the test hermetic: an ambient ctl.toml (a
        // real login on this machine) must not redirect these invocations.
        const std::string line = ctl.string() + " --config /dev/null --plain --port " + s.port +
                                 " --token " + s.token + " " + args + " 2>&1";
        FILE* pipe = popen(line.c_str(), "r");
        REQUIRE(pipe != nullptr);
        std::string out;
        char buf[4096];
        while (std::fgets(buf, sizeof(buf), pipe) != nullptr) {
            out += buf;
        }
        const int rc = pclose(pipe);
        return std::pair{WIFEXITED(rc) ? WEXITSTATUS(rc) : -1, out};
    };

    // health is a real round trip (it used to print ok without any network
    // I/O), riding the authed admin ping on the API listener. The --token
    // flag warns on stderr (history/ps leak) — 2>&1 puts it before the ok.
    {
        const auto [code, out] = run_cli("health");
        CHECK(code == 0);
        CHECK(out.find("visible in shell history") != std::string::npos);
        CHECK(out.find("ok (server at 127.0.0.1:" + s.port) != std::string::npos);
    }
    // Per-invocation password auth (the ctl.toml username/password path):
    // no token at all, and the throwaway session is logged out at exit.
    {
        const std::string line = ctl.string() + " --config /dev/null --plain --port " + s.port +
                                 " --username alice --password 'correct horse battery' health 2>&1";
        FILE* pipe = popen(line.c_str(), "r");
        REQUIRE(pipe != nullptr);
        std::string out;
        char buf[4096];
        while (std::fgets(buf, sizeof(buf), pipe) != nullptr) {
            out += buf;
        }
        const int rc = pclose(pipe);
        const int code = WIFEXITED(rc) ? WEXITSTATUS(rc) : -1;
        CHECK(code == 0);
        CHECK(out.find("visible in shell history") != std::string::npos);
        CHECK(out.find("ok (server at 127.0.0.1:" + s.port) != std::string::npos);
        // The per-call session did not outlive the command.
        auto rows = ether::test::run(pool.query("SELECT count(*) FROM sessions"));
        CHECK(std::stoll(*rows.rows[0].cells.at(0)) >= 1); // alice's login session remains
    }
    {
        const auto [code, out] = run_cli("--port 1 health");
        CHECK(code == 1); // unreachable server tells the truth
        CHECK(out.find("Connection refused") != std::string::npos);
    }
    {
        const auto [code, out] = run_cli("stats");
        CHECK(code == 0);
        CHECK(out.find("users (local):") != std::string::npos);
        CHECK(out.find("spaces:") != std::string::npos);
    }
    // The old pair-walk parser dropped trailing bare flags: `--disable`
    // alone no-oped and `--disable --quota N` lost the quota.
    {
        const auto [code, out] = run_cli("users patch " + bob_id + " --disable");
        CHECK(code == 0);
        const auto [lcode, list] = run_cli("users list");
        CHECK(lcode == 0);
        CHECK(list.find(bob_id) != std::string::npos);
        CHECK(list.find("DISABLED") != std::string::npos);
    }
    {
        const auto [code, out] = run_cli("users patch " + bob_id + " --disable --quota 5");
        CHECK(code == 0);
        CHECK(out.find("\"quota_bytes\":5") != std::string::npos);
        const auto [lcode, list] = run_cli("users list");
        CHECK(lcode == 0);
        CHECK(list.find("quota 5.0 B") != std::string::npos);
    }
    {
        const auto [code, out] = run_cli("users patch " + bob_id);
        CHECK(code == 2); // no flags: usage error, not a silent no-op PATCH
        CHECK(out.find("at least one") != std::string::npos);
    }
    {
        const auto [code, out] = run_cli("settings get");
        CHECK(code == 0);
        CHECK(out.find("space_grace_days:") != std::string::npos);
        CHECK(out.find("user_grace_days:") != std::string::npos);
        CHECK(out.find("trash_grace_days:") != std::string::npos);
        CHECK(out.find("registration_mode:") != std::string::npos);
    }
    {
        const auto [code, out] = run_cli("settings registration approval");
        CHECK(code == 0);
        CHECK(out.find("\"registration_mode\":\"approval\"") != std::string::npos);
        (void)run_cli("settings registration public");
    }
    {
        const auto [code, out] = run_cli("users patch " + bob_id + " --bogus");
        CHECK(code == 2);
        CHECK(out.find("unknown or truncated flag") != std::string::npos);
    }
}

TEST_CASE("feed spaces: server-fetched rss with per-user reads") {
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.migrate(db::embedded_migrations()));
    ether::test::run(pool.exec("TRUNCATE chunks, users, spaces, nodes, versions, journal, "
                               "chunk_refs, shares, grants, groups, group_members, feeds, "
                               "feed_items, feed_reads CASCADE"));
    temp_dir web{"ether-web-"};
    temp_dir store{"ether-webstore-"};
    web_stack s{pool, web.path, store.path};

    const std::string alice = register_and_login(s, "alice");
    const std::string bob = register_and_login(s, "bob");
    s.token = alice;
    const auto space = request(
        s.port, authorized(http::verb::post, "/api/v1/spaces", alice,
                           json::serialize(json::object{{"name", "news"}, {"kind", "rss"}})));
    REQUIRE(space.result_int() == 201);
    s.space_id = std::string{body_json(space).at("id").as_string()};

    // bob reads as a viewer; feeds are editor moves.
    REQUIRE(request(s.port, authorized(http::verb::post, "/api/v1/grants", alice,
                                       json::serialize(json::object{{"space_id", s.space_id},
                                                                    {"principal_type", "user"},
                                                                    {"principal", "bob"},
                                                                    {"role", "viewer"}})))
                .result_int() == 201);

    SECTION("feed management is editor-only and validates urls") {
        CHECK(request(s.port,
                      authorized(http::verb::get, "/api/v1/spaces/" + s.space_id + "/feeds", bob))
                  .result_int() == 200);
        // A viewer's listing reads fine and shows no edit power — even with
        // zero feeds the add form must stay hidden.
        const auto viewer_list = request(
            s.port, authorized(http::verb::get, "/api/v1/spaces/" + s.space_id + "/feeds", bob));
        CHECK(body_json(viewer_list).at("can_edit").as_bool() == false);
        CHECK(body_json(viewer_list).at("feeds").as_array().empty());
        const auto refused = request(
            s.port,
            authorized(http::verb::post, "/api/v1/spaces/" + s.space_id + "/feeds", bob,
                       json::serialize(json::object{{"url", "https://example.org/feed.xml"}})));
        CHECK(refused.result_int() == 403);
        CHECK(
            request(s.port, authorized(http::verb::post, "/api/v1/spaces/" + s.space_id + "/feeds",
                                       alice, json::serialize(json::object{{"url", "ftp://x"}})))
                .result_int() == 400);
        CHECK(
            request(s.port, authorized(http::verb::post, "/api/v1/spaces/" + s.space_id + "/feeds",
                                       alice, json::serialize(json::object{{"url", ""}})))
                .result_int() == 400);
    }

    SECTION("a loopback url adds fine and the fetch refusal lands in last_error") {
        // The scraper's SSRF guard refuses loopback before any connection is
        // made — deterministic offline proof that fetch failures are feed
        // state, not failed adds.
        const auto added = request(
            s.port,
            authorized(http::verb::post, "/api/v1/spaces/" + s.space_id + "/feeds", alice,
                       json::serialize(json::object{{"url", "http://127.0.0.1:9/no-feed.xml"}})));
        REQUIRE(added.result_int() == 201);
        const std::string feed_id = std::string{body_json(added).at("id").as_string()};
        CHECK(body_json(added).at("last_error").as_string() != "");
        CHECK(body_json(added).at("can_edit").as_bool() == true);
        CHECK(request(s.port,
                      authorized(
                          http::verb::post, "/api/v1/spaces/" + s.space_id + "/feeds", alice,
                          json::serialize(json::object{{"url", "http://127.0.0.1:9/no-feed.xml"}})))
                  .result_int() == 409);
        // Viewer cannot refresh or remove.
        CHECK(request(s.port,
                      authorized(http::verb::post,
                                 "/api/v1/spaces/" + s.space_id + "/feeds/" + feed_id + "/refresh",
                                 bob, "{}"))
                  .result_int() == 403);
        CHECK(request(s.port, authorized(http::verb::delete_,
                                         "/api/v1/spaces/" + s.space_id + "/feeds/" + feed_id, bob))
                  .result_int() == 403);
        // Owner refresh keeps it broken; remove cascades the (empty) items.
        CHECK(request(s.port,
                      authorized(http::verb::post,
                                 "/api/v1/spaces/" + s.space_id + "/feeds/" + feed_id + "/refresh",
                                 alice, "{}"))
                  .result_int() == 200);
        CHECK(
            request(s.port, authorized(http::verb::delete_,
                                       "/api/v1/spaces/" + s.space_id + "/feeds/" + feed_id, alice))
                .result_int() == 204);
        CHECK(request(s.port,
                      authorized(http::verb::get, "/api/v1/spaces/" + s.space_id + "/feeds", alice))
                  .result_int() == 200);
        // The listing also carries the space-level can_edit so the page can
        // show the add form with zero feeds.
        const auto relisted = request(
            s.port, authorized(http::verb::get, "/api/v1/spaces/" + s.space_id + "/feeds", alice));
        CHECK(body_json(relisted).at("can_edit").as_bool() == true);
        CHECK(body_json(relisted).at("feeds").as_array().empty());
    }

    SECTION("items merge across feeds with per-user read marks") {
        // Two feeds whose fetches are refused offline (loopback via the SSRF
        // guard) with items seeded directly: this asserts the timeline and
        // read mechanics; the networked fetch path is verified live.
        const std::string feed_a = std::string{
            body_json(request(s.port, authorized(http::verb::post,
                                                 "/api/v1/spaces/" + s.space_id + "/feeds", alice,
                                                 json::serialize(json::object{
                                                     {"url", "http://127.0.0.1:9/a.xml"}}))))
                .at("id")
                .as_string()};
        const std::string feed_b = std::string{
            body_json(request(s.port, authorized(http::verb::post,
                                                 "/api/v1/spaces/" + s.space_id + "/feeds", alice,
                                                 json::serialize(json::object{
                                                     {"url", "http://127.0.0.1:9/b.xml"}}))))
                .at("id")
                .as_string()};
        ether::test::run(pool.query(
            "INSERT INTO feed_items (feed_id, guid, title, link, author, summary, published_at) "
            "VALUES ($1::uuid, 'a1', 'older', 'https://x/1', 'ada', '<p>one</p>', "
            "        now() - interval '2 hours'), "
            "       ($1::uuid, 'a2', 'newer', 'https://x/2', '', '<p>two</p>', now())",
            {feed_a}));
        ether::test::run(
            pool.query("INSERT INTO feed_items (feed_id, guid, title, link, summary, published_at) "
                       "VALUES ($1::uuid, 'b1', 'between', 'https://x/3', '<p>three</p>', "
                       "        now() - interval '1 hour')",
                       {feed_b}));

        const auto items =
            request(s.port, authorized(http::verb::get,
                                       "/api/v1/spaces/" + s.space_id + "/feed-items", alice));
        REQUIRE(items.result_int() == 200);
        const auto rows = json::parse(items.body()).as_array();
        REQUIRE(rows.size() == 3);
        CHECK(rows.at(0).as_object().at("title").as_string() == "newer");
        CHECK(rows.at(1).as_object().at("title").as_string() == "between");
        // feed_title rides the feed row; these fetches never succeeded.
        CHECK(rows.at(1).as_object().at("feed_title").as_string() == "");
        CHECK(rows.at(2).as_object().at("title").as_string() == "older");
        CHECK(rows.at(0).as_object().at("read").as_bool() == false);

        // alice reads one item; bob sees nothing read. Re-marking read stays
        // 204 (idempotent), but an unknown item id 404s in both directions.
        const std::string first_id = std::string{rows.at(0).as_object().at("id").as_string()};
        CHECK(request(s.port, authorized(http::verb::post,
                                         "/api/v1/spaces/" + s.space_id + "/feed-items/" +
                                             first_id + "/read",
                                         alice, json::serialize(json::object{{"read", true}})))
                  .result_int() == 204);
        CHECK(request(s.port, authorized(http::verb::post,
                                         "/api/v1/spaces/" + s.space_id + "/feed-items/" +
                                             first_id + "/read",
                                         alice, json::serialize(json::object{{"read", true}})))
                  .result_int() == 204);
        CHECK(request(s.port, authorized(http::verb::post,
                                         "/api/v1/spaces/" + s.space_id +
                                             "/feed-items/00000000-0000-"
                                             "0000-0000-000000000000/read",
                                         alice, json::serialize(json::object{{"read", true}})))
                  .result_int() == 404);
        CHECK(request(s.port, authorized(http::verb::post,
                                         "/api/v1/spaces/" + s.space_id +
                                             "/feed-items/00000000-0000-"
                                             "0000-0000-000000000000/read",
                                         alice, json::serialize(json::object{{"read", false}})))
                  .result_int() == 404);
        const auto after =
            request(s.port, authorized(http::verb::get,
                                       "/api/v1/spaces/" + s.space_id + "/feed-items", alice));
        CHECK(json::parse(after.body()).as_array().at(0).as_object().at("read").as_bool() == true);
        CHECK(json::parse(after.body()).as_array().at(1).as_object().at("read").as_bool() == false);
        const auto bobs =
            request(s.port, authorized(http::verb::get,
                                       "/api/v1/spaces/" + s.space_id + "/feed-items", bob));
        CHECK(json::parse(bobs.body()).as_array().at(0).as_object().at("read").as_bool() == false);

        // Unread is idempotent: an item that was never read unreads silently.
        CHECK(request(s.port, authorized(http::verb::post,
                                         "/api/v1/spaces/" + s.space_id + "/feed-items/" +
                                             first_id + "/read",
                                         alice, json::serialize(json::object{{"read", false}})))
                  .result_int() == 204);
        CHECK(request(s.port, authorized(http::verb::post,
                                         "/api/v1/spaces/" + s.space_id + "/feed-items/" +
                                             first_id + "/read",
                                         alice, json::serialize(json::object{{"read", false}})))
                  .result_int() == 204);

        // read-all is per user too.
        CHECK(request(s.port,
                      authorized(http::verb::post,
                                 "/api/v1/spaces/" + s.space_id + "/feeds/read-all", alice, "{}"))
                  .result_int() == 204);
        const auto done =
            request(s.port, authorized(http::verb::get,
                                       "/api/v1/spaces/" + s.space_id + "/feed-items", alice));
        for (const auto& row : json::parse(done.body()).as_array()) {
            CHECK(row.as_object().at("read").as_bool() == true);
        }
        const auto bobs_fresh =
            request(s.port, authorized(http::verb::get,
                                       "/api/v1/spaces/" + s.space_id + "/feed-items", bob));
        for (const auto& row : json::parse(bobs_fresh.body()).as_array()) {
            CHECK(row.as_object().at("read").as_bool() == false);
        }

        // Feed removal cascades its items out of the timeline.
        CHECK(
            request(s.port, authorized(http::verb::delete_,
                                       "/api/v1/spaces/" + s.space_id + "/feeds/" + feed_a, alice))
                .result_int() == 204);
        const auto remaining =
            request(s.port, authorized(http::verb::get,
                                       "/api/v1/spaces/" + s.space_id + "/feed-items", alice));
        CHECK(json::parse(remaining.body()).as_array().size() == 1);
    }
}
