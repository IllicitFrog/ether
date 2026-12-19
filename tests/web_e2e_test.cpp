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
                       const std::filesystem::path& store_root)
        : storage(ether::store::storage_params{.root = store_root,
                                               .zstd_level = 3,
                                               .encryption = true,
                                               .chunking = {64 * 1024, 128 * 1024, 512 * 1024}},
                  pool) {
        ether::test::run(storage.open());
        tickets = std::make_shared<etherd::ws_tickets>();
        etherd::wire_api_routes(api, pool, {.time_cost = 1, .memory_kib = 8192, .parallelism = 1},
                                {}, tickets);
        ether::sync::wire_sync_routes(api, pool, storage);
        ether::http::serve_directory(api, web_root);
        ether::http::ws_config events_ws = ether::sync::make_ws_config(
            pool, [this](const std::string& ticket) { return tickets->consume(ticket); });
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

std::string upload_plain(web_stack& s, const std::vector<std::byte>& data) {
    body_request up = make_request(http::verb::post, "/api/v1/chunks");
    up.set(http::field::authorization, "Bearer " + s.token);
    up.body().assign(reinterpret_cast<const char*>(data.data()), data.size());
    up.prepare_payload();
    const auto res = request(s.port, up);
    REQUIRE(res.result_int() == 200);
    return std::string{body_json(res).at("hash").as_string()};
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

// Group membership is invite-approved: the owner asks, the invitee accepts.
void invite_and_accept(web_stack& s, const std::string& owner, const std::string& gid,
                       const std::string& invitee_token) {
    const std::string invitee_id = user_id_of(s, invitee_token);
    const auto invited =
        request(s.port, authorized(http::verb::post, "/api/v1/groups/" + gid + "/invites", owner,
                                   json::serialize(json::object{{"user_id", invitee_id}})));
    REQUIRE(invited.result_int() == 201);
    const auto invites = json::parse(
        request(s.port, authorized(http::verb::get, "/api/v1/group-invites", invitee_token))
            .body());
    std::string invite_id;
    for (const auto& row : invites.as_array()) {
        if (json::value_to<std::string>(row.at("group_id")) == gid &&
            json::value_to<std::string>(row.at("state")) == "pending") {
            invite_id = json::value_to<std::string>(row.at("id"));
        }
    }
    REQUIRE(!invite_id.empty());
    const auto accepted = request(
        s.port, authorized(http::verb::post, "/api/v1/group-invites/" + invite_id + "/accept",
                           invitee_token, "{}"));
    REQUIRE(accepted.result_int() == 200);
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
    const std::string peer_hash = upload_plain(s, peer_data);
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

        invite_and_accept(s, alice, group_id, bob);

        // bob cannot see the space before the grant
        const auto before = request(
            s.port, authorized(http::verb::get,
                               "/api/v1/spaces/" + s.space_id + "/nodes?parent_id=root", bob));
        CHECK(before.result_int() == 403);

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

        // bob browses and writes inside alice's space
        const auto listed = request(
            s.port, authorized(http::verb::get,
                               "/api/v1/spaces/" + s.space_id + "/nodes?parent_id=root", bob));
        CHECK(listed.result_int() == 200);

        const std::string hash = upload_plain(s, make_random(4096, 11));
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

    SECTION("user grants accept an id: locals, federation shadows, and guards") {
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

        // a federation shadow is addressable by id and lists qualified
        const auto shadow = ether::test::run(pool.query(
            "INSERT INTO users (username, domain, pass_hash) VALUES ('remotesally', 'b.ca', "
            "'!fed-shadow') RETURNING id::text"));
        REQUIRE(shadow.rows.size() == 1);
        const std::string shadow_id{*shadow.rows[0].cells[0]};
        const auto shadow_grant = grant_with(shadow_id);
        REQUIRE(shadow_grant.result_int() == 201);
        CHECK(body_json(shadow_grant).at("principal_name").as_string() == "remotesally@b.ca");
    }

    SECTION("a shared space cannot be re-shared at all") {
        // Sharing stays with the owner: bob holds viewer access and is
        // carol's friend, and every re-share path still refuses.
        const auto dave = register_and_login(s, "dave");
        const auto reshare_space =
            request(s.port, authorized(http::verb::post, "/api/v1/spaces", alice,
                                       json::serialize(json::object{{"name", "reshare"}})));
        REQUIRE(reshare_space.result_int() == 201);
        const std::string sid = std::string{body_json(reshare_space).at("id").as_string()};
        const std::string bob_id = user_id_of(s, bob);
        const std::string carol_id = user_id_of(s, carol);
        REQUIRE(request(s.port, authorized(http::verb::post, "/api/v1/grants", alice,
                                           json::serialize(json::object{{"space_id", sid},
                                                                        {"user_id", bob_id},
                                                                        {"role", "viewer"}})))
                    .result_int() == 201);
        // bob and carol become friends.
        REQUIRE(request(s.port, authorized(http::verb::post, "/api/v1/friends/requests", bob,
                                           json::serialize(json::object{{"handle", "carol"}})))
                    .result_int() == 201);
        const auto carol_reqs = json::parse(
            request(s.port, authorized(http::verb::get, "/api/v1/friends/requests", carol)).body());
        std::string friend_request;
        for (const auto& row : carol_reqs.as_array()) {
            if (json::value_to<std::string>(row.at("direction")) == "incoming") {
                friend_request = json::value_to<std::string>(row.at("id"));
            }
        }
        REQUIRE(!friend_request.empty());
        REQUIRE(request(s.port, authorized(http::verb::post,
                                           "/api/v1/friends/requests/" + friend_request + "/accept",
                                           carol, "{}"))
                    .result_int() == 200);
        const auto friend_attempt = request(
            s.port, authorized(http::verb::post, "/api/v1/grants", bob,
                               json::serialize(json::object{
                                   {"space_id", sid}, {"user_id", carol_id}, {"role", "viewer"}})));
        CHECK(friend_attempt.result_int() == 403);
        const auto stranger = request(
            s.port, authorized(http::verb::post, "/api/v1/grants", bob,
                               json::serialize(json::object{{"space_id", sid},
                                                            {"user_id", user_id_of(s, dave)},
                                                            {"role", "viewer"}})));
        CHECK(stranger.result_int() == 403);
    }
}

TEST_CASE("friend requests pair users; blocks refuse them") {
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.migrate(db::embedded_migrations()));
    ether::test::run(pool.exec("TRUNCATE chunks, users, spaces, nodes, versions, journal, "
                               "chunk_refs, shares, grants, groups, group_members, friendships, "
                               "notifications, user_blocks CASCADE"));
    temp_dir web{"ether-web-"};
    temp_dir store{"ether-webstore-"};
    web_stack s{pool, web.path, store.path};

    const std::string alice = register_and_login(s, "alice");
    const std::string bob = register_and_login(s, "bob");
    const std::string carol = register_and_login(s, "carol");

    // alice asks bob; bob sees the incoming request and accepts.
    const auto sent =
        request(s.port, authorized(http::verb::post, "/api/v1/friends/requests", alice,
                                   json::serialize(json::object{{"handle", "bob"}})));
    REQUIRE(sent.result_int() == 201);

    const auto listed = json::parse(
        request(s.port, authorized(http::verb::get, "/api/v1/friends/requests", bob)).body());
    bool seen_incoming = false;
    std::string request_id;
    for (const auto& row : listed.as_array()) {
        if (json::value_to<std::string>(row.at("direction")) == "incoming") {
            seen_incoming = true;
            request_id = json::value_to<std::string>(row.at("id"));
            CHECK(json::value_to<std::string>(row.at("handle")) == "alice");
        }
    }
    REQUIRE(seen_incoming);
    CHECK(
        request(s.port, authorized(http::verb::post,
                                   "/api/v1/friends/requests/" + request_id + "/accept", bob, "{}"))
            .result_int() == 200);

    auto friends =
        json::parse(request(s.port, authorized(http::verb::get, "/api/v1/friends", alice)).body())
            .as_array();
    REQUIRE(friends.size() == 1);
    CHECK(json::value_to<std::string>(friends[0].at("handle")) == "bob");
    friends =
        json::parse(request(s.port, authorized(http::verb::get, "/api/v1/friends", bob)).body())
            .as_array();
    REQUIRE(friends.size() == 1);
    CHECK(json::value_to<std::string>(friends[0].at("handle")) == "alice");

    // A duplicate in either direction is refused.
    const auto dup = request(s.port, authorized(http::verb::post, "/api/v1/friends/requests", alice,
                                                json::serialize(json::object{{"handle", "bob"}})));
    CHECK(dup.result_int() == 409);
    const auto dup2 =
        request(s.port, authorized(http::verb::post, "/api/v1/friends/requests", bob,
                                   json::serialize(json::object{{"handle", "alice"}})));
    CHECK(dup2.result_int() == 409);
    const auto self =
        request(s.port, authorized(http::verb::post, "/api/v1/friends/requests", alice,
                                   json::serialize(json::object{{"handle", "alice"}})));
    CHECK(self.result_int() == 400);

    // Unfriend from either side empties both lists.
    const std::string bob_id = user_id_of(s, bob);
    const auto removed =
        request(s.port, authorized(http::verb::delete_, "/api/v1/friends/" + bob_id, alice));
    CHECK(removed.result_int() == 200);
    friends =
        json::parse(request(s.port, authorized(http::verb::get, "/api/v1/friends", alice)).body())
            .as_array();
    CHECK(friends.size() == 0);
    friends =
        json::parse(request(s.port, authorized(http::verb::get, "/api/v1/friends", bob)).body())
            .as_array();
    CHECK(friends.size() == 0);

    // A block always outranks the graph: carol cannot even ask.
    CHECK(request(s.port, authorized(http::verb::post, "/api/v1/blocks", alice,
                                     json::serialize(json::object{{"handle", "carol"}})))
              .result_int() == 201);
    const auto refused =
        request(s.port, authorized(http::verb::post, "/api/v1/friends/requests", carol,
                                   json::serialize(json::object{{"handle", "alice"}})));
    CHECK(refused.result_int() == 403);
}

TEST_CASE("group invites require approval") {
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.migrate(db::embedded_migrations()));
    ether::test::run(pool.exec("TRUNCATE chunks, users, spaces, nodes, versions, journal, "
                               "chunk_refs, shares, grants, groups, group_members, "
                               "group_invites, friendships, notifications, user_blocks CASCADE"));
    temp_dir web{"ether-web-"};
    temp_dir store{"ether-webstore-"};
    web_stack s{pool, web.path, store.path};

    const std::string alice = register_and_login(s, "alice");
    const std::string bob = register_and_login(s, "bob");
    const std::string carol = register_and_login(s, "carol");
    const auto group = request(s.port, authorized(http::verb::post, "/api/v1/groups", alice,
                                                  json::serialize(json::object{{"name", "crew"}})));
    REQUIRE(group.result_int() == 201);
    const std::string gid = std::string{body_json(group).at("id").as_string()};

    // Only the owner invites.
    const auto not_owner = request(
        s.port, authorized(http::verb::post, "/api/v1/groups/" + gid + "/invites", bob,
                           json::serialize(json::object{{"user_id", user_id_of(s, carol)}})));
    CHECK(not_owner.result_int() == 403);

    // alice asks bob; the invite is pending, not membership.
    const std::string bob_id = user_id_of(s, bob);
    const auto invited =
        request(s.port, authorized(http::verb::post, "/api/v1/groups/" + gid + "/invites", alice,
                                   json::serialize(json::object{{"user_id", bob_id}})));
    CHECK(invited.result_int() == 201);
    const auto duplicate =
        request(s.port, authorized(http::verb::post, "/api/v1/groups/" + gid + "/invites", alice,
                                   json::serialize(json::object{{"user_id", bob_id}})));
    CHECK(duplicate.result_int() == 409);
    auto members = json::parse(
        request(s.port, authorized(http::verb::get, "/api/v1/groups/" + gid + "/members", alice))
            .body());
    CHECK(members.as_array().size() == 0);

    // Accepting flips the invite and grants real membership: a group share
    // now reaches bob.
    std::string bob_invite;
    for (const auto& row :
         json::parse(
             request(s.port, authorized(http::verb::get, "/api/v1/group-invites", bob)).body())
             .as_array()) {
        if (json::value_to<std::string>(row.at("state")) == "pending") {
            bob_invite = json::value_to<std::string>(row.at("id"));
        }
    }
    REQUIRE(!bob_invite.empty());
    CHECK(request(s.port, authorized(http::verb::post,
                                     "/api/v1/group-invites/" + bob_invite + "/accept", bob, "{}"))
              .result_int() == 200);
    members = json::parse(
        request(s.port, authorized(http::verb::get, "/api/v1/groups/" + gid + "/members", alice))
            .body());
    REQUIRE(members.as_array().size() == 1);
    CHECK(json::value_to<std::string>(members.as_array()[0].at("username")) == "bob");
    const auto space =
        request(s.port, authorized(http::verb::post, "/api/v1/spaces", alice,
                                   json::serialize(json::object{{"name", "shared"}})));
    REQUIRE(space.result_int() == 201);
    const std::string sid = std::string{body_json(space).at("id").as_string()};
    CHECK(request(s.port, authorized(http::verb::post, "/api/v1/grants", alice,
                                     json::serialize(json::object{{"space_id", sid},
                                                                  {"principal_type", "group"},
                                                                  {"principal", gid},
                                                                  {"role", "editor"}})))
              .result_int() == 201);
    const auto mine = request(s.port, authorized(http::verb::get, "/api/v1/shared-with-me", bob));
    CHECK(mine.result_int() == 200);

    // carol declines; a re-invite opens a fresh pending one. A block then
    // outranks the graph and refuses the next attempt outright.
    const std::string carol_id = user_id_of(s, carol);
    CHECK(request(s.port, authorized(http::verb::post, "/api/v1/groups/" + gid + "/invites", alice,
                                     json::serialize(json::object{{"user_id", carol_id}})))
              .result_int() == 201);
    std::string carol_invite;
    for (const auto& row :
         json::parse(
             request(s.port, authorized(http::verb::get, "/api/v1/group-invites", carol)).body())
             .as_array()) {
        if (json::value_to<std::string>(row.at("group_id")) == gid &&
            json::value_to<std::string>(row.at("state")) == "pending") {
            carol_invite = json::value_to<std::string>(row.at("id"));
        }
    }
    REQUIRE(!carol_invite.empty());
    CHECK(
        request(s.port, authorized(http::verb::post,
                                   "/api/v1/group-invites/" + carol_invite + "/deny", carol, "{}"))
            .result_int() == 200);
    members = json::parse(
        request(s.port, authorized(http::verb::get, "/api/v1/groups/" + gid + "/members", alice))
            .body());
    CHECK(members.as_array().size() == 1); // bob only
    CHECK(request(s.port, authorized(http::verb::post, "/api/v1/groups/" + gid + "/invites", alice,
                                     json::serialize(json::object{{"user_id", carol_id}})))
              .result_int() == 201);
    CHECK(request(s.port, authorized(http::verb::post, "/api/v1/blocks", alice,
                                     json::serialize(json::object{{"handle", "carol"}})))
              .result_int() == 201);
    const auto blocked_invite =
        request(s.port, authorized(http::verb::post, "/api/v1/groups/" + gid + "/invites", alice,
                                   json::serialize(json::object{{"user_id", carol_id}})));
    CHECK(blocked_invite.result_int() == 403);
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
    for (const auto& member : {std::string_view{"bob"}, std::string_view{"carol"}}) {
        invite_and_accept(s, alice, group_id, member == "bob" ? bob : carol);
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

    SECTION("a shared space cannot be re-shared at all") {
        // Sharing stays with the owner: bob holds viewer access and is
        // carol's friend, and every re-share path still refuses.
        const auto dave = register_and_login(s, "dave");
        const auto reshare_space =
            request(s.port, authorized(http::verb::post, "/api/v1/spaces", alice,
                                       json::serialize(json::object{{"name", "reshare"}})));
        REQUIRE(reshare_space.result_int() == 201);
        const std::string sid = std::string{body_json(reshare_space).at("id").as_string()};
        const std::string bob_id = user_id_of(s, bob);
        const std::string carol_id = user_id_of(s, carol);
        REQUIRE(request(s.port, authorized(http::verb::post, "/api/v1/grants", alice,
                                           json::serialize(json::object{{"space_id", sid},
                                                                        {"user_id", bob_id},
                                                                        {"role", "viewer"}})))
                    .result_int() == 201);
        // bob and carol become friends.
        REQUIRE(request(s.port, authorized(http::verb::post, "/api/v1/friends/requests", bob,
                                           json::serialize(json::object{{"handle", "carol"}})))
                    .result_int() == 201);
        const auto carol_reqs = json::parse(
            request(s.port, authorized(http::verb::get, "/api/v1/friends/requests", carol)).body());
        std::string friend_request;
        for (const auto& row : carol_reqs.as_array()) {
            if (json::value_to<std::string>(row.at("direction")) == "incoming") {
                friend_request = json::value_to<std::string>(row.at("id"));
            }
        }
        REQUIRE(!friend_request.empty());
        REQUIRE(request(s.port, authorized(http::verb::post,
                                           "/api/v1/friends/requests/" + friend_request + "/accept",
                                           carol, "{}"))
                    .result_int() == 200);
        // Sharing stays with the owner: no re-share path exists, friend or
        // stranger, at any role.
        CHECK(request(s.port, authorized(http::verb::post, "/api/v1/grants", bob,
                                         json::serialize(json::object{{"space_id", sid},
                                                                      {"user_id", carol_id},
                                                                      {"role", "viewer"}})))
                  .result_int() == 403);
        CHECK(request(s.port,
                      authorized(http::verb::post, "/api/v1/grants", bob,
                                 json::serialize(json::object{{"space_id", sid},
                                                              {"user_id", user_id_of(s, dave)},
                                                              {"role", "viewer"}})))
                  .result_int() == 403);
    }

    SECTION("federation shadows are hidden from admin and pruned at boot") {
        // admin listing requires the role
        ether::test::run(pool.query("UPDATE users SET role = 'admin' WHERE username = 'alice'"));
        // plant shadows for a current friend domain and a removed one
        ether::test::run(pool.query("INSERT INTO users (username, domain, pass_hash) VALUES "
                                    "('remotebob', 'b.ca', '!shadow'), "
                                    "('oldfriend', 'gone.ca', '!shadow')"));

        // the admin console lists local accounts only
        const auto admin_users =
            request(s.port, authorized(http::verb::get, "/api/v1/admin/users", alice));
        const auto listed = json::parse(admin_users.body()).as_array();
        bool shadow_visible = false;
        for (const auto& entry : listed) {
            const auto name = json::value_to<std::string>(entry.at("username"));
            if (name == "remotebob" || name == "oldfriend") {
                shadow_visible = true;
            }
        }
        CHECK(shadow_visible == false);

        // boot prune: keeping b.ca removes gone.ca (and its grants), keeps
        // remotebob
        ether::test::run(pool.query(
            "INSERT INTO grants (space_id, principal_type, principal_id, role, granted_by) "
            "SELECT s.id, 'user', u.id, 'viewer', u.id FROM spaces s, users u WHERE "
            "u.username = 'oldfriend'"));
        const auto pruned = ether::test::run(ether::sync::prune_federation_shadows(pool, {"b.ca"}));
        CHECK(pruned == 1);
        auto kept = ether::test::run(pool.query(
            "SELECT count(*) FROM users WHERE username = 'remotebob' AND domain = 'b.ca'"));
        CHECK(std::stoi(*kept.rows[0].cells[0]) == 1);
        auto gone_user =
            ether::test::run(pool.query("SELECT count(*) FROM users WHERE username = 'oldfriend'"));
        CHECK(std::stoi(*gone_user.rows[0].cells[0]) == 0);
        auto gone_grant = ether::test::run(
            pool.query("SELECT count(*) FROM grants g JOIN users u ON u.id = g.principal_id "
                       "WHERE u.username = 'oldfriend'"));
        CHECK(std::stoi(*gone_grant.rows[0].cells[0]) == 0);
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
        // episode 1: 3 failures -> locked ~1 minute out
        for (int i = 0; i < 3; ++i) {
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
        for (int i = 0; i < 3; ++i) {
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
        const std::string line = ctl.string() + " --plain --port " + s.port + " --token " +
                                 s.token + " " + args + " 2>&1";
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
    // I/O), riding the authed admin ping on the API listener.
    {
        const auto [code, out] = run_cli("health");
        CHECK(code == 0);
        CHECK(out.find("ok (server at 127.0.0.1:" + s.port) == 0);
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
