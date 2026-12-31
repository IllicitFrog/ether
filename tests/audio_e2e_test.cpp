// Audio spaces e2e: the shared transport (editor-only writes, optimistic
// concurrency), track listing, commit-time tag extraction with covers,
// client-measured durations and the ranged content streaming the player
// seeks with.
#include <boost/asio.hpp>
#include <boost/beast.hpp>
#include <boost/json.hpp>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <random>
#include <thread>

#include <ether/api/api.hpp>
#include <ether/audio/audio.hpp>
#include <ether/auth/sessions.hpp>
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

// Checked-in tagged files (generated with ffmpeg); the expectations compare
// against what ether::audio extracts from the same bytes, never hardcoded.
std::vector<std::byte> read_fixture(const std::string& name) {
    const std::filesystem::path path =
        std::filesystem::path{ETHER_SOURCE_DIR} / "tests" / "fixtures" / name;
    std::ifstream in{path, std::ios::binary | std::ios::ate};
    REQUIRE(in.is_open());
    const std::streamoff size = in.tellg();
    in.seekg(0);
    std::vector<std::byte> bytes(static_cast<std::size_t>(size));
    in.read(reinterpret_cast<char*>(bytes.data()), size);
    REQUIRE(static_cast<std::streamoff>(bytes.size()) == size);
    return bytes;
}

const json::object& find_track(const json::object& listing, const std::string& node_id) {
    for (const auto& track : listing.at("tracks").as_array()) {
        if (track.as_object().at("id").as_string() == node_id) {
            return track.as_object();
        }
    }
    FAIL("track not in listing: " << node_id);
    return listing; // unreachable
}

std::string used_bytes_of(db::pool& pool, const std::string& username) {
    const auto rows = ether::test::run(
        pool.query("SELECT used_bytes::text FROM users WHERE username = $1", {username}));
    REQUIRE(rows.rows.size() == 1);
    return *rows.rows[0].cells[0];
}

} // namespace

TEST_CASE("audio spaces: shared transport, durations and ranged streaming") {
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.migrate(db::embedded_migrations()));
    ether::test::run(pool.exec("TRUNCATE chunks, users, spaces, nodes, versions, journal, "
                               "chunk_refs, shares, grants, groups, group_members, audio_meta, "
                               "audio_player, audio_covers, audio_playlists, "
                               "audio_playlist_items CASCADE"));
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

    SECTION("commit-time tags fill the side table; covers stream from the dedup table") {
        const auto listing_of = [&](const std::string& token) {
            return body_json(
                request(s.port, authorized(http::verb::get,
                                           "/api/v1/spaces/" + sid + "/audio/tracks", token)));
        };

        // Quota counts the file, not the extracted cover.
        const auto before = used_bytes_of(pool, "alice");
        const std::vector<std::byte> bytes = read_fixture("audio_tagged.mp3");
        const auto expected = ether::audio::extract_meta(bytes);
        REQUIRE(expected.has_value());
        const std::string node =
            create_file(s, alice, sid, "tagged.mp3", upload_plain(s, alice, bytes), bytes.size());
        CHECK(std::stoll(used_bytes_of(pool, "alice")) - std::stoll(before) ==
              static_cast<std::int64_t>(bytes.size()));

        const json::object listing = listing_of(bob);
        const json::object row = find_track(listing, node);
        CHECK(row.at("title").as_string() == expected->title);
        CHECK(row.at("artist").as_string() == expected->artist);
        CHECK(row.at("album").as_string() == expected->album);
        CHECK(row.at("album_artist").as_string() == expected->album_artist);
        CHECK(row.at("genre").as_string() == expected->genre);
        CHECK(row.at("codec").as_string() == expected->codec);
        CHECK(row.at("track_no").as_int64() == expected->track_no);
        CHECK(row.at("year").as_int64() == expected->year);
        CHECK(row.at("duration_ms").as_int64() == expected->duration_ms);
        CHECK(row.at("has_cover").as_bool() == true);

        // The cover endpoint serves the embedded picture to any space member;
        // outsiders get the usual role refusal.
        const auto cover = request(
            s.port, authorized(http::verb::get, "/api/v1/nodes/" + node + "/audio-cover", alice));
        REQUIRE(cover.result_int() == 200);
        CHECK(std::string{cover[http::field::content_type]} == expected->cover_mime);
        const std::string cover_body{reinterpret_cast<const char*>(cover.body().data()),
                                     cover.body().size()};
        const std::string want_cover{reinterpret_cast<const char*>(expected->cover.data()),
                                     expected->cover.size()};
        CHECK(cover_body == want_cover);
        CHECK(
            request(s.port, authorized(http::verb::get,
                                       "/api/v1/nodes/" + node + "/audio-cover?token=" + bob, bob))
                .result_int() == 200);
        CHECK(request(s.port,
                      authorized(http::verb::get, "/api/v1/nodes/" + node + "/audio-cover", carol))
                  .result_int() == 403);

        // Untagged files list fine, just without metadata — and without a row
        // built on nothing (the browser still measures their duration). The
        // ASCII prefix keeps the random tail from sniffing as any container.
        std::vector<std::byte> junk = make_random(900, 7);
        for (std::size_t i = 0; i < 16; ++i) {
            junk[i] = static_cast<std::byte>('e' + (i % 7));
        }
        const std::string plain =
            create_file(s, alice, sid, "untagged.mp3", upload_plain(s, alice, junk), junk.size());
        const json::object plain_row = find_track(listing_of(bob), plain);
        CHECK(plain_row.at("title").as_string().empty());
        CHECK(plain_row.at("has_cover").as_bool() == false);
        CHECK(plain_row.at("duration_ms").as_int64() == 0);
        CHECK(request(s.port,
                      authorized(http::verb::get, "/api/v1/nodes/" + plain + "/audio-cover", alice))
                  .result_int() == 404);

        // A new version re-extracts: stale tags from the old file go away.
        const std::vector<std::byte> bytes2 = read_fixture("audio_tagged2.mp3");
        const auto expected2 = ether::audio::extract_meta(bytes2);
        REQUIRE(expected2.has_value());
        const auto recom = request(
            s.port,
            authorized(
                http::verb::post, "/api/v1/nodes/" + node + "/versions", alice,
                json::serialize(json::object{
                    {"chunks", json::array{json::object{{"hash", upload_plain(s, alice, bytes2)},
                                                        {"size", bytes2.size()},
                                                        {"offset", 0}}}},
                    {"size", bytes2.size()}})));
        REQUIRE(recom.result_int() == 201);
        const json::object updated = find_track(listing_of(bob), node);
        CHECK(updated.at("title").as_string() == expected2->title);
        CHECK(updated.at("artist").as_string() == expected2->artist);
        CHECK(updated.at("duration_ms").as_int64() == expected2->duration_ms);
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

    SECTION("playlists: CRUD, validation and the queue-aware advance") {
        // Only editors write playlists; viewers read.
        const auto created = request(
            s.port, authorized(http::verb::post, "/api/v1/spaces/" + sid + "/audio/playlists",
                               alice, json::serialize(json::object{{"name", "Mixtape"}})));
        REQUIRE(created.result_int() == 201);
        const std::string plid = std::string{body_json(created).at("id").as_string()};
        CHECK(request(s.port,
                      authorized(http::verb::post, "/api/v1/spaces/" + sid + "/audio/playlists",
                                 bob, json::serialize(json::object{{"name", "nope"}})))
                  .result_int() == 403);
        CHECK(request(s.port, authorized(http::verb::get,
                                         "/api/v1/spaces/" + sid + "/audio/playlists", bob))
                  .result_int() == 200);
        CHECK(request(s.port, authorized(http::verb::get,
                                         "/api/v1/spaces/" + sid + "/audio/playlists", carol))
                  .result_int() == 403);
        CHECK(
            request(s.port, authorized(http::verb::get,
                                       "/api/v1/spaces/" + sid +
                                           "/audio/playlists/00000000-0000-0000-0000-000000000000",
                                       alice))
                .result_int() == 404);

        // Items are a full replace; order is playlist order, not name order.
        const auto items_put = [&](const json::array& ids) {
            return request(s.port,
                           authorized(http::verb::put,
                                      "/api/v1/spaces/" + sid + "/audio/playlists/" + plid, alice,
                                      json::serialize(json::object{{"node_ids", ids}})));
        };
        REQUIRE(items_put(json::array{node_b, node_a}).result_int() == 200);
        const auto full = body_json(
            request(s.port, authorized(http::verb::get,
                                       "/api/v1/spaces/" + sid + "/audio/playlists/" + plid, bob)));
        CHECK(full.at("name").as_string() == "Mixtape");
        const auto& ordered = full.at("tracks").as_array();
        REQUIRE(ordered.size() == 2);
        CHECK(ordered[0].as_object().at("id").as_string() == node_b);
        CHECK(ordered[1].as_object().at("id").as_string() == node_a);
        CHECK(ordered[0].as_object().at("title").as_string().empty()); // untagged fixtures

        // Validation: duplicates and non-audio or foreign nodes refuse.
        CHECK(items_put(json::array{node_a, node_a}).result_int() == 400);
        const std::vector<std::byte> text = make_random(20, 8);
        const std::string node_txt =
            create_file(s, alice, sid, "notes.txt", upload_plain(s, alice, text), text.size());
        CHECK(items_put(json::array{node_txt}).result_int() == 400);
        const auto files_space = request(
            s.port,
            authorized(http::verb::post, "/api/v1/spaces", alice,
                       json::serialize(json::object{{"name", "other"}, {"kind", "files"}})));
        REQUIRE(files_space.result_int() == 201);
        const std::string files_sid = std::string{body_json(files_space).at("id").as_string()};
        const std::string foreign = create_file(s, alice, files_sid, "elsewhere.mp3",
                                                upload_plain(s, alice, make_random(30, 9)), 30);
        CHECK(items_put(json::array{foreign}).result_int() == 400);
        // A rename rides the same endpoint.
        const auto renamed =
            request(s.port, authorized(http::verb::put,
                                       "/api/v1/spaces/" + sid + "/audio/playlists/" + plid, alice,
                                       json::serialize(json::object{{"name", "Road trip"}})));
        REQUIRE(renamed.result_int() == 200);
        CHECK(body_json(renamed).at("name").as_string() == "Road trip");

        // Queue-aware transport: playing a playlist makes it the room's order.
        // Every write expects the version it saw, so the helper reads first.
        const auto queue_put = [&](const std::string& node, std::int64_t pos, const char* mode) {
            const auto current = body_json(request(
                s.port, authorized(http::verb::get, "/api/v1/spaces/" + sid + "/player", alice)));
            json::object body{{"position_ms", 0},
                              {"playing", true},
                              {"expected_version", current.at("version").as_int64()},
                              {"playlist_id", plid},
                              {"playlist_pos", pos}};
            body["node_id"] = node;
            if (mode != nullptr) {
                body["repeat_mode"] = mode;
            }
            return authorized(http::verb::put, "/api/v1/spaces/" + sid + "/player", alice,
                              json::serialize(body));
        };
        CHECK(request(s.port, queue_put(node_b, 99, nullptr)).result_int() == 400);
        CHECK(
            request(s.port, authorized(http::verb::put, "/api/v1/spaces/" + sid + "/player", alice,
                                       json::serialize(json::object{
                                           {"position_ms", 0},
                                           {"playing", true},
                                           {"expected_version", 0},
                                           {"playlist_id", plid},
                                           {"playlist_pos", 0},
                                           {"node_id", "00000000-0000-0000-0000-000000000000"}})))
                .result_int() == 404);
        const auto queued = request(s.port, queue_put(node_b, 0, nullptr));
        REQUIRE(queued.result_int() == 200);
        CHECK(body_json(queued).at("playlist_id").as_string() == plid);
        CHECK(body_json(queued).at("playlist_pos").as_int64() == 0);

        ether::test::run(pool.query("INSERT INTO audio_meta (node_id, space_id, duration_ms) "
                                    "VALUES ($1::uuid, $2::uuid, 1500), ($3::uuid, $2::uuid, 1500)",
                                    {node_a, sid, node_b}));
        // Past beta's end the queue walks to alpha — name order would have
        // stopped (beta is last by name).
        ether::test::run(pool.query(
            "UPDATE audio_player SET updated_at = now() - interval '5 seconds' WHERE space_id = "
            "$1::uuid",
            {sid}));
        CHECK(ether::test::run(ether::sync::advance_audio_players(pool)) == 1);
        auto state = body_json(
            request(s.port, authorized(http::verb::get, "/api/v1/spaces/" + sid + "/player", bob)));
        CHECK(state.at("node_id").as_string() == node_a);
        CHECK(state.at("playlist_pos").as_int64() == 1);
        // repeat off: the queue is over, the player stops.
        ether::test::run(pool.query(
            "UPDATE audio_player SET updated_at = now() - interval '5 seconds' WHERE space_id = "
            "$1::uuid",
            {sid}));
        CHECK(ether::test::run(ether::sync::advance_audio_players(pool)) == 1);
        state = body_json(
            request(s.port, authorized(http::verb::get, "/api/v1/spaces/" + sid + "/player", bob)));
        CHECK(state.at("node_id").is_null());
        CHECK(state.at("playing").as_bool() == false);
        // repeat_all wraps back to the first item.
        const auto wrap = request(s.port, queue_put(node_a, 1, "all"));
        REQUIRE(wrap.result_int() == 200);
        CHECK(body_json(wrap).at("repeat_mode").as_string() == "all");
        ether::test::run(pool.query(
            "UPDATE audio_player SET updated_at = now() - interval '5 seconds' WHERE space_id = "
            "$1::uuid",
            {sid}));
        CHECK(ether::test::run(ether::sync::advance_audio_players(pool)) == 1);
        state = body_json(
            request(s.port, authorized(http::verb::get, "/api/v1/spaces/" + sid + "/player", bob)));
        CHECK(state.at("node_id").as_string() == node_b);
        CHECK(state.at("playlist_pos").as_int64() == 0);
        // repeat_one restarts the same track in place.
        const auto one = request(s.port, queue_put(node_b, 0, "one"));
        REQUIRE(one.result_int() == 200);
        ether::test::run(pool.query(
            "UPDATE audio_player SET updated_at = now() - interval '5 seconds' WHERE space_id = "
            "$1::uuid",
            {sid}));
        CHECK(ether::test::run(ether::sync::advance_audio_players(pool)) == 1);
        state = body_json(
            request(s.port, authorized(http::verb::get, "/api/v1/spaces/" + sid + "/player", bob)));
        CHECK(state.at("node_id").as_string() == node_b);
        CHECK(state.at("playlist_pos").as_int64() == 0);

        // Deleting the playlist detaches the queue without stopping the room.
        CHECK(
            request(s.port, authorized(http::verb::delete_,
                                       "/api/v1/spaces/" + sid + "/audio/playlists/" + plid, alice))
                .result_int() == 204);
        state = body_json(
            request(s.port, authorized(http::verb::get, "/api/v1/spaces/" + sid + "/player", bob)));
        CHECK(state.at("playing").as_bool() == true);
        CHECK(state.at("playlist_id").is_null());
    }

    SECTION("a backup round-trip carries playlists back by track name") {
        const auto created = request(
            s.port, authorized(http::verb::post, "/api/v1/spaces/" + sid + "/audio/playlists",
                               alice, json::serialize(json::object{{"name", "Keeper"}})));
        REQUIRE(created.result_int() == 201);
        const std::string plid = std::string{body_json(created).at("id").as_string()};
        REQUIRE(request(s.port,
                        authorized(http::verb::put,
                                   "/api/v1/spaces/" + sid + "/audio/playlists/" + plid, alice,
                                   json::serialize(
                                       json::object{{"node_ids", json::array{node_a, node_b}}})))
                    .result_int() == 200);

        const auto archive_res =
            request(s.port, authorized(http::verb::get, "/api/v1/me/backup", alice));
        REQUIRE(archive_res.result_int() == 200);
        const std::string archive_text{reinterpret_cast<const char*>(archive_res.body().data()),
                                       archive_res.body().size()};
        const std::string archive_hash = upload_plain(
            s, alice,
            std::vector<std::byte>{
                reinterpret_cast<const std::byte*>(archive_text.data()),
                reinterpret_cast<const std::byte*>(archive_text.data() + archive_text.size())});
        const auto restore = request(
            s.port,
            authorized(http::verb::post, "/api/v1/me/backup/restore", alice,
                       json::serialize(json::object{
                           {"size", static_cast<std::int64_t>(archive_text.size())},
                           {"chunks", json::array{json::object{
                                          {"hash", archive_hash},
                                          {"size", static_cast<std::int64_t>(archive_text.size())},
                                          {"offset", 0}}}}})));
        REQUIRE(restore.result_int() == 201);
        // The restored audio space carries the same playlists, in order.
        // /api/v1/spaces answers a bare array, so parse without body_json.
        const auto spaces =
            json::parse(
                request(s.port, authorized(http::verb::get, "/api/v1/spaces", alice)).body())
                .as_array();
        std::string restored_sid;
        for (const auto& sp : spaces) {
            if (std::string_view{sp.as_object().at("name").as_string()}.starts_with(
                    "Restored tunes")) {
                restored_sid = std::string{sp.as_object().at("id").as_string()};
            }
        }
        REQUIRE(!restored_sid.empty());
        const auto lists = body_json(request(
            s.port, authorized(http::verb::get,
                               "/api/v1/spaces/" + restored_sid + "/audio/playlists", alice)));
        REQUIRE(lists.at("playlists").as_array().size() == 1);
        const std::string restored_plid =
            std::string{lists.at("playlists").as_array()[0].as_object().at("id").as_string()};
        const auto full =
            body_json(request(s.port, authorized(http::verb::get,
                                                 "/api/v1/spaces/" + restored_sid +
                                                     "/audio/playlists/" + restored_plid,
                                                 alice)));
        const auto& tracks = full.at("tracks").as_array();
        REQUIRE(tracks.size() == 2);
        // alpha and beta come back under fresh node ids; order survives.
        CHECK(tracks[0].as_object().at("name").as_string() == "alpha.mp3");
        CHECK(tracks[1].as_object().at("name").as_string() == "beta.flac");
    }

    SECTION("musicbrainz: stubbed lookups apply to the side table only") {
        const std::vector<std::byte> bytes = read_fixture("audio_tagged.mp3");
        const std::string node =
            create_file(s, alice, sid, "song.mp3", upload_plain(s, alice, bytes), bytes.size());
        // The committed tags stay in the file; the lookup only writes meta.
        const auto user_rows = ether::test::run(
            pool.query("SELECT id::text, username FROM users WHERE username = 'alice'", {}));
        REQUIRE(user_rows.rows.size() == 1);
        const ether::auth::user alice_user{.id = *user_rows.rows[0].cells[0],
                                           .username = *user_rows.rows[0].cells[1]};

        std::string searched_url;
        const ether::sync::musicbrainz_fetcher fetch = [&](const std::string& url)
            -> net::awaitable<std::optional<ether::sync::mb_fetch_result>> {
            searched_url = url;
            if (url.find("musicbrainz.org/ws/2/recording") != std::string::npos) {
                const std::string body =
                    R"({"recordings":[{"id":"rec-1","score":100,)"
                    R"("title":"Real Title","length":42000,)"
                    R"("artist-credit":[{"name":"Real Artist","joinphrase":" feat. "},)"
                    R"({"name":"Someone"}],"first-release-date":"1999-12-31",)"
                    R"("genres":[{"name":"Jazz Fusion","count":12},{"name":"Jazz","count":9}],)"
                    R"("releases":[{"id":"11111111-2222-3333-4444-555555555555","title":"Real Album",)"
                    R"("date":"1999"}]}]})";
                co_return ether::sync::mb_fetch_result{
                    .status = 200, .mime = "application/json", .body = body};
            }
            // Cover Art Archive: a tiny PNG (magic bytes) for rel-1.
            std::string png;
            png += std::string{"\x89PNG\r\n\x1a\n", 8};
            png.resize(9000, 'x'); // bigger than the btree index limit
            co_return ether::sync::mb_fetch_result{.status = 200, .mime = "image/png", .body = png};
        };

        // The search URL carries the percent-encoded query; the trimmed
        // result keeps the fields the web renders.
        const auto listed = ether::test::run(ether::sync::musicbrainz_search(
            pool, alice_user, sid, "Real Artist Real Song", "recording", fetch));
        CHECK(searched_url ==
              "https://musicbrainz.org/ws/2/recording/?query=Real%20Artist%20Real%20Song&fmt=json"
              "&limit=25");
        const auto found = json::parse(listed).as_object();
        const auto& recordings = found.at("recordings").as_array();
        REQUIRE(recordings.size() == 1);
        CHECK(recordings[0].as_object().at("id").as_string() == "rec-1");
        CHECK(recordings[0].as_object().at("title").as_string() == "Real Title");
        CHECK(recordings[0].as_object().at("artist").as_string() == "Real Artist feat. Someone");
        // The loudest genre vote rides along for the modal to apply.
        CHECK(recordings[0].as_object().at("genre").as_string() == "Jazz Fusion");
        CHECK(recordings[0].as_object().at("duration_ms").as_int64() == 42000);
        CHECK(recordings[0]
                  .as_object()
                  .at("releases")
                  .as_array()[0]
                  .as_object()
                  .at("id")
                  .as_string() == "11111111-2222-3333-4444-555555555555");

        // Apply writes the chosen fields + cover; the file bytes are intact.
        const std::string before = used_bytes_of(pool, "alice");
        const ether::sync::musicbrainz_fields fields{.title = "Real Title",
                                                     .artist = "Real Artist",
                                                     .album = "Real Album",
                                                     .album_artist = "Real Album Artist",
                                                     .track_no = 7,
                                                     .year = 1999,
                                                     .genre = "Jazz Fusion"};
        ether::test::run(ether::sync::musicbrainz_apply(pool, alice_user, node, fields,
                                                        "11111111-2222-3333-4444-555555555555",
                                                        42'000, true, fetch));
        CHECK(used_bytes_of(pool, "alice") == before); // covers charge no quota
        const auto listing = body_json(request(
            s.port, authorized(http::verb::get, "/api/v1/spaces/" + sid + "/audio/tracks", bob)));
        const json::object row = find_track(listing, node);
        CHECK(row.at("title").as_string() == "Real Title");
        CHECK(row.at("album_artist").as_string() == "Real Album Artist");
        CHECK(row.at("track_no").as_int64() == 7);
        CHECK(row.at("year").as_int64() == 1999);
        CHECK(row.at("genre").as_string() == "Jazz Fusion");
        // Apply never touches the duration: the file's own measurement stands.
        const auto file_meta = ether::audio::extract_meta(bytes);
        REQUIRE(file_meta.has_value());
        CHECK(row.at("duration_ms").as_int64() == file_meta->duration_ms);
        CHECK(row.at("has_cover").as_bool() == true);
        const auto cover = request(
            s.port, authorized(http::verb::get, "/api/v1/nodes/" + node + "/audio-cover", alice));
        REQUIRE(cover.result_int() == 200);
        CHECK(std::string{cover[http::field::content_type]} == "image/png");

        // A partial apply keeps the rest of the row (COALESCE semantics).
        const ether::sync::musicbrainz_fields only_title{
            .title = "Better Title", .artist = "", .album = "", .album_artist = "", .genre = ""};
        ether::test::run(ether::sync::musicbrainz_apply(pool, alice_user, node, only_title, "", 0,
                                                        false, fetch));
        const auto after = body_json(request(
            s.port, authorized(http::verb::get, "/api/v1/spaces/" + sid + "/audio/tracks", bob)));
        const json::object kept = find_track(after, node);
        CHECK(kept.at("title").as_string() == "Better Title");
        CHECK(kept.at("artist").as_string() == "Real Artist");
        // Empty genre in a partial apply keeps the applied tag (COALESCE).
        CHECK(kept.at("genre").as_string() == "Jazz Fusion");
        CHECK(kept.at("has_cover").as_bool() == true);

        // Apply onto a file TagLib cannot parse (no row at commit): the
        // duration is unknown and stored as 0 — the advance pass must leave
        // such a track alone instead of ending it right after its start.
        const std::vector<std::byte> junk(64, std::byte{0x41});
        const std::string raw =
            create_file(s, alice, sid, "raw.mp3", upload_plain(s, alice, junk), junk.size());
        ether::test::run(
            ether::sync::musicbrainz_apply(pool, alice_user, raw, fields, "", 0, false, fetch));
        const auto raw_listed = body_json(request(
            s.port, authorized(http::verb::get, "/api/v1/spaces/" + sid + "/audio/tracks", bob)));
        const json::object raw_row = find_track(raw_listed, raw);
        CHECK(raw_row.at("title").as_string() == "Real Title");
        CHECK(raw_row.at("duration_ms").as_int64() == 0);
        REQUIRE(request(s.port, player_put(alice, sid, raw.c_str(), 0, true, 0)).result_int() ==
                200);
        ether::test::run(pool.query("UPDATE audio_player SET updated_at = now() - interval "
                                    "'5 seconds' WHERE space_id = $1::uuid",
                                    {sid}));
        CHECK(ether::test::run(ether::sync::advance_audio_players(pool)) == 0);
        const auto still = ether::test::run(pool.query(
            "SELECT node_id::text, playing::text FROM audio_player WHERE space_id = $1::uuid",
            {sid}));
        REQUIRE(still.rows.size() == 1);
        CHECK(*still.rows[0].cells[0] == raw);
        CHECK(still.rows[0].cells[1].value_or("false") == "true");
    }

    SECTION("album match: release detail normalizes, cover fetched once per release") {
        const std::vector<std::byte> bytes = read_fixture("audio_tagged.mp3");
        const std::string album_a =
            create_file(s, alice, sid, "01 alpha.mp3", upload_plain(s, alice, bytes), bytes.size());
        const std::string album_b =
            create_file(s, alice, sid, "02 beta.mp3", upload_plain(s, alice, bytes), bytes.size());
        const auto user_rows = ether::test::run(
            pool.query("SELECT id::text, username FROM users WHERE username = 'alice'", {}));
        const ether::auth::user alice_user{.id = *user_rows.rows[0].cells[0],
                                           .username = *user_rows.rows[0].cells[1]};

        int caa_calls = 0;
        const ether::sync::musicbrainz_fetcher fetch = [&](const std::string& url)
            -> net::awaitable<std::optional<ether::sync::mb_fetch_result>> {
            if (url.find("ws/2/release/11111111-2222-3333-4444-555555555555?") !=
                std::string::npos) {
                const std::string body =
                    R"({"title":"Real Album","date":"1999-12-31",)"
                    R"("genres":[{"name":"Modal Jazz","count":7},{"name":"Jazz","count":5}],)"
                    R"("artist-credit":[{"name":"Real Artist","joinphrase":""}],)"
                    R"("media":[{"position":1,"format":"CD","tracks":[)"
                    R"({"id":"rec-1","position":1,"title":"Alpha","length":180000,)"
                    R"("artist-credit":[{"name":"Real Artist","joinphrase":""}],)"
                    R"("recording":{"genres":[{"name":"Hard Bop","count":6}]}},)"
                    R"({"id":"rec-2","position":2,"title":"Beta","length":200000}]}]})";
                co_return ether::sync::mb_fetch_result{
                    .status = 200, .mime = "application/json", .body = body};
            }
            if (url.find("coverartarchive.org") != std::string::npos) {
                caa_calls += 1;
                std::string png;
                png += std::string{"\x89PNG\r\n\x1a\n", 8};
                png.resize(9000, 'x'); // bigger than the btree index limit
                co_return ether::sync::mb_fetch_result{
                    .status = 200, .mime = "image/png", .body = png};
            }
            co_return std::nullopt;
        };

        // The detail endpoint normalizes one release into a track list.
        const auto detail =
            json::parse(ether::test::run(ether::sync::musicbrainz_release(
                                             pool, alice_user, sid,
                                             "11111111-2222-3333-4444-555555555555", fetch))
                            .c_str());
        CHECK(detail.as_object().at("title").as_string() == "Real Album");
        CHECK(detail.as_object().at("artist").as_string() == "Real Artist");
        CHECK(detail.as_object().at("year").as_int64() == 1999);
        // Release-level votes seed the album genre…
        CHECK(detail.as_object().at("genre").as_string() == "Modal Jazz");
        const auto& tracks = detail.as_object().at("tracks").as_array();
        REQUIRE(tracks.size() == 2);
        CHECK(tracks[0].as_object().at("position").as_int64() == 1);
        CHECK(tracks[0].as_object().at("title").as_string() == "Alpha");
        CHECK(tracks[0].as_object().at("length_ms").as_int64() == 180000);
        // …and a recording with its own votes outranks the album seed: Alpha
        // keeps its recording genre. Beta has none of its own — the trim
        // reports that honestly and the web modal fills from the release.
        CHECK(tracks[0].as_object().at("genre").as_string() == "Hard Bop");
        CHECK(tracks[1].as_object().at("genre").as_string() == "");
        // A track without its own credit belongs to the release artist.
        CHECK(tracks[1].as_object().at("artist").as_string() == "Real Artist");

        // A batch apply with cover=true on every node fetches CAA once; the
        // rest ride the release-cover cache.
        const ether::sync::musicbrainz_fields alpha{.title = "Alpha",
                                                    .artist = "Real Artist",
                                                    .album = "Real Album",
                                                    .album_artist = "Real Album Artist",
                                                    .track_no = 1,
                                                    .year = 1999,
                                                    .genre = "Modal Jazz"};
        ether::test::run(ether::sync::musicbrainz_apply(pool, alice_user, album_a, alpha,
                                                        "11111111-2222-3333-4444-555555555555",
                                                        42'000, true, fetch));
        const ether::sync::musicbrainz_fields beta{.title = "Beta",
                                                   .artist = "Real Artist",
                                                   .album = "Real Album",
                                                   .album_artist = "Real Album Artist",
                                                   .track_no = 2,
                                                   .year = 1999,
                                                   .genre = ""};
        ether::test::run(ether::sync::musicbrainz_apply(pool, alice_user, album_b, beta,
                                                        "11111111-2222-3333-4444-555555555555",
                                                        42'000, true, fetch));
        CHECK(caa_calls == 1);
        const auto listing = body_json(request(
            s.port, authorized(http::verb::get, "/api/v1/spaces/" + sid + "/audio/tracks", bob)));
        CHECK(find_track(listing, album_a).at("title").as_string() == "Alpha");
        CHECK(find_track(listing, album_b).at("title").as_string() == "Beta");
        CHECK(find_track(listing, album_a).at("has_cover").as_bool() == true);
        CHECK(find_track(listing, album_b).at("has_cover").as_bool() == true);
        // Alpha's apply carries the release genre; beta's carries none, so the
        // fixture's committed tag survives untouched.
        CHECK(find_track(listing, album_a).at("genre").as_string() == "Modal Jazz");
        CHECK(find_track(listing, album_b).at("genre").as_string() == "Testpop");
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

        // A suffix longer than the file serves the whole file (RFC 7233),
        // reported as 206 over the full range — not a one-byte slice.
        const auto big_suffix = fetch(node_a, "bytes=-5000");
        REQUIRE(big_suffix.result_int() == 206);
        CHECK(big_suffix.body().size() == bytes_a.size());
        CHECK(std::string{big_suffix[http::field::content_range]} == "bytes 0-1199/1200");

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
