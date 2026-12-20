// Audio spaces e2e: the shared transport (editor-only writes, optimistic
// concurrency), track listing, client-measured durations and the ranged
// content streaming the player seeks with.
#include <boost/asio.hpp>
#include <boost/beast.hpp>
#include <boost/json.hpp>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <filesystem>
#include <random>
#include <thread>

#include <ether/api/api.hpp>
#include <ether/db/migrations.hpp>
#include <ether/http/server.hpp>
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

struct audio_stack {
    ether::http::registry metrics;
    ether::http::router api;
    ether::http::ws_hub hub;
    ether::store::store storage;
    net::io_context io;
    std::unique_ptr<ether::http::server> server;
    std::thread runner;
    std::string port;

    audio_stack(db::pool& pool, const std::filesystem::path& store_root)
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

    ~audio_stack() {
        server->stop();
        io.stop();
        if (runner.joinable()) {
            runner.join();
        }
    }
};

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

std::string register_and_login(const audio_stack& s, const std::string& username) {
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

std::string upload_plain(const audio_stack& s, const std::string& token,
                         const std::vector<std::byte>& data) {
    body_request up = make_request(http::verb::post, "/api/v1/chunks");
    up.set(http::field::authorization, "Bearer " + token);
    up.body().assign(reinterpret_cast<const char*>(data.data()), data.size());
    up.prepare_payload();
    const auto res = request(s.port, up);
    REQUIRE(res.result_int() == 200);
    return std::string{body_json(res).at("hash").as_string()};
}

std::string create_file(const audio_stack& s, const std::string& token, const std::string& space_id,
                        const std::string& name, const std::string& hash, std::size_t size) {
    const auto created = request(
        s.port,
        authorized(http::verb::post, "/api/v1/spaces/" + space_id + "/nodes", token,
                   json::serialize(json::object{
                       {"name", name},
                       {"kind", "file"},
                       {"chunks",
                        json::array{json::object{{"hash", hash}, {"size", size}, {"offset", 0}}}},
                       {"size", size}})));
    REQUIRE(created.result_int() == 201);
    return std::string{body_json(created).at("node").as_object().at("id").as_string()};
}

// The player's control payload, spelled once.
body_request player_put(const std::string& token, const std::string& sid, const char* node_id,
                        std::int64_t position, bool playing, std::int64_t version) {
    json::object body{
        {"position_ms", position}, {"playing", playing}, {"expected_version", version}};
    body["node_id"] = node_id == nullptr ? json::value{} : json::value{node_id};
    return authorized(http::verb::put, "/api/v1/spaces/" + sid + "/player", token,
                      json::serialize(body));
}

} // namespace

TEST_CASE("audio spaces: shared transport, durations and ranged streaming") {
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.migrate(db::embedded_migrations()));
    ether::test::run(pool.exec("TRUNCATE chunks, users, spaces, nodes, versions, journal, "
                               "chunk_refs, shares, grants, groups, group_members, audio_meta, "
                               "audio_player CASCADE"));
    temp_dir store{"ether-audiostore-"};
    audio_stack s{pool, store.path};

    const std::string alice = register_and_login(s, "alice");
    const std::string bob = register_and_login(s, "bob");
    const std::string carol = register_and_login(s, "carol");
    const auto space = request(
        s.port, authorized(http::verb::post, "/api/v1/spaces", alice,
                           json::serialize(json::object{{"name", "tunes"}, {"kind", "audio"}})));
    REQUIRE(space.result_int() == 201);
    const std::string sid = std::string{body_json(space).at("id").as_string()};
    // bob listens (viewer); the transport is editor territory.
    REQUIRE(request(s.port, authorized(http::verb::post, "/api/v1/grants", alice,
                                       json::serialize(json::object{{"space_id", sid},
                                                                    {"principal_type", "user"},
                                                                    {"principal", "bob"},
                                                                    {"role", "viewer"}})))
                .result_int() == 201);

    const std::vector<std::byte> bytes_a = make_random(1200, 1);
    const std::string node_a =
        create_file(s, alice, sid, "alpha.mp3", upload_plain(s, alice, bytes_a), bytes_a.size());
    const std::vector<std::byte> bytes_b = make_random(150'000, 2); // crosses a chunk boundary
    const std::string node_b =
        create_file(s, alice, sid, "beta.flac", upload_plain(s, alice, bytes_b), bytes_b.size());

    SECTION("the player routes live in audio spaces only") {
        const auto files_space = request(
            s.port,
            authorized(http::verb::post, "/api/v1/spaces", alice,
                       json::serialize(json::object{{"name", "plain"}, {"kind", "files"}})));
        REQUIRE(files_space.result_int() == 201);
        const std::string files_sid = std::string{body_json(files_space).at("id").as_string()};
        CHECK(request(s.port,
                      authorized(http::verb::get, "/api/v1/spaces/" + files_sid + "/player", alice))
                  .result_int() == 400);
        CHECK(request(s.port, authorized(http::verb::get,
                                         "/api/v1/spaces/" + files_sid + "/audio/tracks", alice))
                  .result_int() == 400);
        CHECK(
            request(s.port,
                    authorized(http::verb::get,
                               "/api/v1/spaces/00000000-0000-0000-0000-000000000000/player", alice))
                .result_int() == 404);
    }

    SECTION("the transport is editor territory") {
        // A viewer reads and cannot write; an outsider reads nothing.
        const auto bob_read =
            request(s.port, authorized(http::verb::get, "/api/v1/spaces/" + sid + "/player", bob));
        CHECK(bob_read.result_int() == 200);
        CHECK(body_json(bob_read).at("can_edit").as_bool() == false);
        CHECK(body_json(bob_read).at("version").as_int64() == 0);
        CHECK(body_json(bob_read).at("playing").as_bool() == false);
        CHECK(request(s.port, player_put(bob, sid, node_a.c_str(), 0, true, 0)).result_int() ==
              403);
        CHECK(
            request(s.port, authorized(http::verb::get, "/api/v1/spaces/" + sid + "/player", carol))
                .result_int() == 403);
        CHECK(request(s.port,
                      authorized(http::verb::get, "/api/v1/spaces/" + sid + "/audio/tracks", carol))
                  .result_int() == 403);

        // The editor's first control creates the row at version 1.
        const auto first = request(s.port, player_put(alice, sid, node_a.c_str(), 0, true, 0));
        REQUIRE(first.result_int() == 200);
        const auto state = body_json(first);
        CHECK(state.at("node_id").as_string() == node_a);
        CHECK(state.at("playing").as_bool() == true);
        CHECK(state.at("version").as_int64() == 1);
        CHECK(state.at("can_edit").as_bool() == true);

        // Stale version → 409; fresh version → 2.
        CHECK(request(s.port, player_put(alice, sid, node_a.c_str(), 500, false, 0)).result_int() ==
              409);
        const auto second = request(s.port, player_put(alice, sid, node_b.c_str(), 500, true, 1));
        REQUIRE(second.result_int() == 200);
        CHECK(body_json(second).at("version").as_int64() == 2);
        CHECK(body_json(second).at("node_id").as_string() == node_b);

        // Validation: bad positions, foreign or non-audio nodes.
        CHECK(request(s.port, player_put(alice, sid, node_a.c_str(), -1, true, 2)).result_int() ==
              400);
        CHECK(request(s.port, player_put(alice, sid, node_a.c_str(), 86'400'000, true, 2))
                  .result_int() == 400);
        const std::vector<std::byte> text = make_random(10, 3);
        const std::string node_txt =
            create_file(s, alice, sid, "notes.txt", upload_plain(s, alice, text), text.size());
        CHECK(request(s.port, player_put(alice, sid, node_txt.c_str(), 0, true, 2)).result_int() ==
              400);
        // A nonexistent node is a 404 (fetch_node's lookup), not a 400.
        CHECK(request(s.port,
                      player_put(alice, sid, "00000000-0000-0000-0000-000000000000", 0, true, 2))
                  .result_int() == 404);
    }

    SECTION("tracks list live audio files only, with durations joined") {
        ether::test::run(pool.query("INSERT INTO audio_meta (node_id, space_id, duration_ms) "
                                    "VALUES ($1::uuid, $2::uuid, 3000)",
                                    {node_a, sid}));
        const auto listing = request(
            s.port, authorized(http::verb::get, "/api/v1/spaces/" + sid + "/audio/tracks", bob));
        REQUIRE(listing.result_int() == 200);
        // Bind the parsed object by value: a bound reference into the
        // temporary would dangle before the checks below read it.
        const json::object listing_obj = body_json(listing);
        const auto& tracks = listing_obj.at("tracks").as_array();
        REQUIRE(tracks.size() == 2);
        CHECK(json::serialize(tracks[0]).find("alpha.mp3") != std::string::npos);
        CHECK(tracks[0].as_object().at("duration_ms").as_int64() == 3000);
        CHECK(tracks[1].as_object().at("duration_ms").as_int64() == 0);

        // Trashing a track drops it (the delete is the soft trash).
        REQUIRE(request(s.port, authorized(http::verb::delete_, "/api/v1/nodes/" + node_a, alice))
                    .result_int() == 204);
        const auto after = request(
            s.port, authorized(http::verb::get, "/api/v1/spaces/" + sid + "/audio/tracks", bob));
        REQUIRE(after.result_int() == 200);
        CHECK(body_json(after).at("tracks").as_array().size() == 1);
    }

    SECTION("durations are member-fillable derived data") {
        CHECK(request(s.port,
                      authorized(http::verb::put, "/api/v1/nodes/" + node_a + "/audio-duration",
                                 bob, json::serialize(json::object{{"duration_ms", 42'500}})))
                  .result_int() == 204);
        // A second measurement overwrites; bounds are enforced.
        CHECK(request(s.port,
                      authorized(http::verb::put, "/api/v1/nodes/" + node_a + "/audio-duration",
                                 alice, json::serialize(json::object{{"duration_ms", 45'000}})))
                  .result_int() == 204);
        CHECK(request(s.port,
                      authorized(http::verb::put, "/api/v1/nodes/" + node_a + "/audio-duration",
                                 alice, json::serialize(json::object{{"duration_ms", 0}})))
                  .result_int() == 400);
        CHECK(request(s.port,
                      authorized(http::verb::put, "/api/v1/nodes/" + node_a + "/audio-duration",
                                 carol, json::serialize(json::object{{"duration_ms", 45'000}})))
                  .result_int() == 403);
        const auto tracks = body_json(request(
            s.port, authorized(http::verb::get, "/api/v1/spaces/" + sid + "/audio/tracks", bob)));
        CHECK(tracks.at("tracks").as_array()[0].as_object().at("duration_ms").as_int64() == 45'000);
    }

    SECTION("the advance loop walks the playlist and stops at its end") {
        ether::test::run(pool.query("INSERT INTO audio_meta (node_id, space_id, duration_ms) "
                                    "VALUES ($1::uuid, $2::uuid, 3000), ($3::uuid, $2::uuid, 2000)",
                                    {node_a, sid, node_b}));
        REQUIRE(request(s.port, player_put(alice, sid, node_a.c_str(), 0, true, 0)).result_int() ==
                200);
        // Not due yet: fresh updated_at means the extrapolated position is ~0.
        CHECK(ether::test::run(ether::sync::advance_audio_players(pool)) == 0);
        // Age the anchor past alpha's duration + grace → beta.
        ether::test::run(pool.query("UPDATE audio_player SET updated_at = now() - interval "
                                    "'5 seconds' WHERE space_id = $1::uuid",
                                    {sid}));
        CHECK(ether::test::run(ether::sync::advance_audio_players(pool)) == 1);
        auto state = body_json(
            request(s.port, authorized(http::verb::get, "/api/v1/spaces/" + sid + "/player", bob)));
        CHECK(state.at("node_id").as_string() == node_b);
        CHECK(state.at("playing").as_bool() == true);
        CHECK(state.at("position_ms").as_int64() == 0);
        // Age past beta: the list is over, the player stops.
        ether::test::run(pool.query("UPDATE audio_player SET updated_at = now() - interval "
                                    "'10 seconds' WHERE space_id = $1::uuid",
                                    {sid}));
        CHECK(ether::test::run(ether::sync::advance_audio_players(pool)) == 1);
        state = body_json(
            request(s.port, authorized(http::verb::get, "/api/v1/spaces/" + sid + "/player", bob)));
        CHECK(state.at("node_id").is_null());
        CHECK(state.at("playing").as_bool() == false);
        // And nothing further is due.
        CHECK(ether::test::run(ether::sync::advance_audio_players(pool)) == 0);
    }

    SECTION("a raced editor beats the advance loop") {
        ether::test::run(pool.query("INSERT INTO audio_meta (node_id, space_id, duration_ms) "
                                    "VALUES ($1::uuid, $2::uuid, 1000)",
                                    {node_a, sid}));
        REQUIRE(request(s.port, player_put(alice, sid, node_a.c_str(), 0, true, 0)).result_int() ==
                200);
        ether::test::run(pool.query("UPDATE audio_player SET updated_at = now() - interval "
                                    "'5 seconds' WHERE space_id = $1::uuid",
                                    {sid}));
        // The editor's stale write no-ops on version; the loop advances.
        CHECK(request(s.port, player_put(alice, sid, node_b.c_str(), 0, true, 0)).result_int() ==
              409);
        CHECK(ether::test::run(ether::sync::advance_audio_players(pool)) == 1);
        const auto state = body_json(
            request(s.port, authorized(http::verb::get, "/api/v1/spaces/" + sid + "/player", bob)));
        CHECK(state.at("node_id").as_string() == node_b);
        // Now an editor writes first: the loop's version check fails.
        const auto raced = request(s.port, player_put(alice, sid, node_a.c_str(), 100, true, 2));
        REQUIRE(raced.result_int() == 200);
        CHECK(ether::test::run(ether::sync::advance_audio_players(pool)) == 0);
    }

    SECTION("content streams in ranges for seeking") {
        // A single-chunk and a multi-chunk file both slice correctly.
        const auto fetch = [&](const std::string& node, const std::string& range) {
            body_request req = make_request(http::verb::get, "/api/v1/nodes/" + node + "/content");
            req.set(http::field::authorization, "Bearer " + alice);
            if (!range.empty()) {
                req.set(http::field::range, range);
            }
            return request(s.port, req);
        };
        const auto check_slice = [&](const body_response& res, const std::vector<std::byte>& src,
                                     std::size_t from, std::size_t to) {
            REQUIRE(res.result_int() == 206);
            const std::string body{reinterpret_cast<const char*>(res.body().data()),
                                   res.body().size()};
            const std::string expect{reinterpret_cast<const char*>(src.data()) + from, to - from};
            CHECK(body == expect);
        };

        // No Range: 200 with the whole file and an Accept-Ranges header.
        const auto whole = fetch(node_a, "");
        CHECK(whole.result_int() == 200);
        CHECK(whole.find(http::field::accept_ranges) != whole.end());
        CHECK(whole.body().size() == bytes_a.size());

        const auto mid = fetch(node_a, "bytes=100-199");
        check_slice(mid, bytes_a, 100, 200);
        CHECK(std::string{mid[http::field::content_range]} == "bytes 100-199/1200");

        const auto tail = fetch(node_a, "bytes=1100-");
        check_slice(tail, bytes_a, 1100, 1200);

        const auto suffix = fetch(node_a, "bytes=-50");
        check_slice(suffix, bytes_a, 1150, 1200);

        CHECK(fetch(node_a, "bytes=5000-").result_int() == 416);
        // Multi-range and malformed headers fall back to the full body.
        CHECK(fetch(node_a, "bytes=0-1,5-6").result_int() == 200);
        CHECK(fetch(node_a, "bytes=xx-5").result_int() == 200);

        // beta spans chunks (150 KiB over 64/128 KiB bounds): a slice across
        // the boundary must stitch seamlessly.
        const auto spanning = fetch(node_b, "bytes=65530-65600");
        check_slice(spanning, bytes_b, 65'530, 65'601);
        const auto deep = fetch(node_b, "bytes=131070-131072");
        check_slice(deep, bytes_b, 131'070, 131'073);
    }
}
