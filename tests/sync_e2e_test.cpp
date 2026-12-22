#include <boost/asio.hpp>
#include <boost/beast.hpp>

#include <boost/json.hpp>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <random>
#include <thread>

#include <ether/api/api.hpp>
#include <ether/auth/password.hpp>
#include <ether/content/compress.hpp>
#include <ether/content/hash.hpp>
#include <ether/db/migrations.hpp>
#include <ether/http/server.hpp>
#include <ether/store/store.hpp>
#include <ether/sync/notifier.hpp>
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

struct stack {
    ether::http::registry metrics;
    ether::http::router api;
    ether::http::ws_hub hub;
    ether::store::store storage;
    ether::sync::notifier notifier;
    net::io_context io;
    std::unique_ptr<ether::http::server> server;
    std::thread runner;
    std::string port;
    std::string token;
    std::string space_id;

    explicit stack(db::pool& pool, const std::filesystem::path& root)
        : storage(ether::store::storage_params{.root = root,
                                               .zstd_level = 3,
                                               .encryption = true,
                                               .chunking = {64 * 1024, 128 * 1024, 512 * 1024}},
                  pool),
          notifier(pool.dsn(), hub) {
        ether::test::run(storage.open());
        etherd::wire_api_routes(api, pool, {.time_cost = 1, .memory_kib = 8192, .parallelism = 1});
        ether::sync::wire_sync_routes(api, pool, storage);
        ether::http::ws_config events_ws = ether::sync::make_ws_config(pool);
        server = std::make_unique<ether::http::server>(
            io, ether::http::server::endpoint{"127.0.0.1", 0}, api, metrics, std::nullopt, &hub,
            &events_ws, 9 * 1024 * 1024);
        port = std::to_string(server->port());
        server->start();
        notifier.start();
        runner = std::thread{[this] { io.run(); }};
    }

    ~stack() {
        server->stop();
        io.stop();
        if (runner.joinable()) {
            runner.join();
        }
        notifier.stop();
    }
};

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

std::vector<std::byte> make_random(std::size_t size, std::uint64_t seed) {
    std::mt19937_64 rng{seed};
    std::vector<std::byte> out;
    out.reserve(size);
    for (std::size_t i = 0; i < size; ++i) {
        out.push_back(static_cast<std::byte>(rng() & 0xFF));
    }
    return out;
}

// Uploads data through the client protocol: chunk, compress, POST /chunks,
// then commit a manifest. Returns the node id.
std::string upload_file(const stack& s, const std::string& name, const std::vector<std::byte>& data,
                        std::uint64_t seed) {
    ether::store::chunker cutter{{64 * 1024, 128 * 1024, 512 * 1024}};
    (void)seed;
    auto chunks = cutter.consume(data);
    for (auto& piece : cutter.flush()) {
        chunks.push_back(std::move(piece));
    }

    json::array manifest;
    std::uint64_t offset = 0;
    for (const auto& piece : chunks) {
        const std::string hex = ether::store::hash_hex(piece);
        const std::vector<std::byte> compressed = ether::store::zstd_compress(piece, 3);
        body_request up = make_request(http::verb::post, "/api/v1/chunks");
        up.set(http::field::authorization, "Bearer " + s.token);
        up.set("X-Ether-Blake3", hex);
        up.body().assign(reinterpret_cast<const char*>(compressed.data()), compressed.size());
        up.prepare_payload();
        const auto uploaded = request(s.port, up);
        REQUIRE(uploaded.result_int() == 204);
        manifest.push_back(json::object{{"hash", hex}, {"size", piece.size()}, {"offset", offset}});
        offset += piece.size();
    }

    const auto created = request(
        s.port,
        authorized(
            http::verb::post, "/api/v1/spaces/" + s.space_id + "/nodes", s.token,
            json::serialize(json::object{
                {"name", name}, {"kind", "file"}, {"chunks", manifest}, {"size", data.size()}})));
    REQUIRE(created.result_int() == 201);
    return std::string{body_json(created).at("node").as_object().at("id").as_string()};
}

// Beast synchronous WebSocket client: connects and waits for one message.
std::string ws_await_event(const std::string& port, const std::string& target) {
    net::io_context io;
    tcp::resolver resolver{io};
    tcp::socket socket{io};
    net::connect(socket, resolver.resolve("127.0.0.1", port));
    beast::websocket::stream<tcp::socket> ws{std::move(socket)};
    ws.handshake("127.0.0.1:" + port, target);
    beast::flat_buffer buffer;
    ws.read(buffer); // server pushes on the next journal commit
    return beast::buffers_to_string(buffer.data());
}

} // namespace

TEST_CASE("two clients converge through journal pulls and ws push") {
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.migrate(db::embedded_migrations()));
    ether::test::run(pool.exec("TRUNCATE chunks, users, spaces, nodes, versions, journal, "
                               "chunk_refs CASCADE"));

    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto root =
        std::filesystem::temp_directory_path() / ("ether-e2e-" + std::to_string(stamp));
    std::filesystem::create_directories(root);
    struct cleanup {
        std::filesystem::path path;
        ~cleanup() {
            std::error_code ec;
            std::filesystem::remove_all(path, ec);
        }
    } cleanup{root};

    stack s{pool, root};

    // "client A" registers and creates a space
    const auto registered = request(
        s.port, make_request(http::verb::post, "/api/v1/auth/register",
                             json::serialize(json::object{{"username", "sync"},
                                                          {"password", "correct horse battery"}})));
    REQUIRE(registered.result_int() == 201);
    const auto login = request(
        s.port, make_request(http::verb::post, "/api/v1/auth/login",
                             json::serialize(json::object{{"username", "sync"},
                                                          {"password", "correct horse battery"}})));
    REQUIRE(login.result_int() == 200);
    s.token = std::string{body_json(login).at("token").as_string()};

    const auto space = request(s.port, authorized(http::verb::post, "/api/v1/spaces", s.token,
                                                  json::serialize(json::object{{"name", "main"}})));
    REQUIRE(space.result_int() == 201);
    s.space_id = std::string{body_json(space).at("id").as_string()};

    // client B (same account, second device) watches the space over WS
    std::string ws_event;
    std::thread watcher([&] {
        try {
            ws_event =
                ws_await_event(s.port, "/api/v1/events?token=" + s.token + "&space=" + s.space_id);
        } catch (const std::exception&) {
            ws_event = "error";
        }
    });

    // client A uploads a file through the chunk protocol
    const auto data = make_random(150 * 1024, 99);
    const std::string node_id = upload_file(s, "converge.bin", data, 99);

    watcher.join();
    REQUIRE(ws_event != "error");
    const auto event = json::parse(ws_event).as_object();
    CHECK(event.at("space").as_string() == s.space_id);
    CHECK(event.at("seq").as_int64() >= 1);

    // both clients pull the journal from zero and see the same history
    const auto changes =
        request(s.port, authorized(http::verb::get,
                                   "/api/v1/spaces/" + s.space_id + "/changes?cursor=0", s.token));
    REQUIRE(changes.result_int() == 200);
    const auto entries = json::parse(changes.body()).as_array();
    REQUIRE(entries.size() == 1);
    CHECK(entries[0].as_object().at("kind").as_string() == "committed");
    CHECK(entries[0].as_object().at("name").as_string() == "converge.bin");

    // downloads reconstruct the exact bytes
    const auto content = request(
        s.port, authorized(http::verb::get, "/api/v1/nodes/" + node_id + "/content", s.token));
    REQUIRE(content.result_int() == 200);
    CHECK(content.body().size() == data.size());
    CHECK(std::equal(content.body().begin(), content.body().end(),
                     reinterpret_cast<const char*>(data.data())));

    // second commit with a stale base produces a conflict copy, converging state
    const auto versions = request(
        s.port, authorized(http::verb::get, "/api/v1/nodes/" + node_id + "/versions", s.token));
    const auto v1 =
        std::string{json::parse(versions.body()).as_array()[0].as_object().at("id").as_string()};

    const auto stale = upload_file(s, "ignored", make_random(150 * 1024, 100), 100);
    (void)stale;
    // commit onto node with base_version = v1 (current already moved on is
    // simulated by committing twice with the same base)
    const auto data2 = make_random(150 * 1024, 101);
    ether::store::chunker cutter{{64 * 1024, 128 * 1024, 512 * 1024}};
    auto pieces = cutter.consume(data2);
    for (auto& piece : cutter.flush()) {
        pieces.push_back(std::move(piece));
    }
    json::array manifest;
    std::uint64_t offset = 0;
    for (const auto& piece : pieces) {
        const std::string hex = ether::store::hash_hex(piece);
        const auto compressed = ether::store::zstd_compress(piece, 3);
        body_request up = make_request(http::verb::post, "/api/v1/chunks");
        up.set(http::field::authorization, "Bearer " + s.token);
        up.set("X-Ether-Blake3", hex);
        up.body().assign(reinterpret_cast<const char*>(compressed.data()), compressed.size());
        up.prepare_payload();
        REQUIRE(request(s.port, up).result_int() == 204);
        manifest.push_back(json::object{{"hash", hex}, {"size", piece.size()}, {"offset", offset}});
        offset += piece.size();
    }
    // device B commits an update first (base v1) -> current moves to v2
    const auto updated = request(
        s.port,
        authorized(http::verb::post, "/api/v1/nodes/" + node_id + "/versions", s.token,
                   json::serialize(json::object{
                       {"chunks", manifest}, {"size", data2.size()}, {"base_version", v1}})));
    REQUIRE(updated.result_int() == 201);
    CHECK_FALSE(body_json(updated).at("conflict_copied").as_bool());

    // device A commits with the stale base v1 -> conflict copy of v2
    const auto data3 = make_random(150 * 1024, 102);
    ether::store::chunker stale_cutter{{64 * 1024, 128 * 1024, 512 * 1024}};
    auto stale_pieces = stale_cutter.consume(data3);
    for (auto& piece : stale_cutter.flush()) {
        stale_pieces.push_back(std::move(piece));
    }
    json::array stale_manifest;
    std::uint64_t stale_offset = 0;
    for (const auto& piece : stale_pieces) {
        const std::string stale_hex = ether::store::hash_hex(piece);
        const auto stale_compressed = ether::store::zstd_compress(piece, 3);
        body_request stale_up = make_request(http::verb::post, "/api/v1/chunks");
        stale_up.set(http::field::authorization, "Bearer " + s.token);
        stale_up.set("X-Ether-Blake3", stale_hex);
        stale_up.body().assign(reinterpret_cast<const char*>(stale_compressed.data()),
                               stale_compressed.size());
        stale_up.prepare_payload();
        REQUIRE(request(s.port, stale_up).result_int() == 204);
        stale_manifest.push_back(
            json::object{{"hash", stale_hex}, {"size", piece.size()}, {"offset", stale_offset}});
        stale_offset += piece.size();
    }
    const auto conflicted = request(
        s.port,
        authorized(http::verb::post, "/api/v1/nodes/" + node_id + "/versions", s.token,
                   json::serialize(json::object{
                       {"chunks", stale_manifest}, {"size", data3.size()}, {"base_version", v1}})));
    REQUIRE(conflicted.result_int() == 201);
    CHECK(body_json(conflicted).at("conflict_copied").as_bool());

    // fresh pull shows: create, B's update, A's stale commit (+ conflict copy)
    const auto after =
        request(s.port, authorized(http::verb::get,
                                   "/api/v1/spaces/" + s.space_id + "/changes?cursor=0", s.token));
    CHECK(json::parse(after.body()).as_array().size() >= 3);

    // tampered chunk uploads are rejected
    body_request bad = make_request(http::verb::post, "/api/v1/chunks");
    bad.set(http::field::authorization, "Bearer " + s.token);
    bad.set("X-Ether-Blake3", std::string(64, '7'));
    bad.body() = "not-a-zstd-frame";
    bad.prepare_payload();
    CHECK(request(s.port, bad).result_int() == 422);
}

// The personal ws channel: chat message inserts and notification inserts ping
// the recipient's 'user:<id>' channel so clients refresh on arrival.
TEST_CASE("chat and notification inserts push over the user ws channel") {
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.migrate(db::embedded_migrations()));
    ether::test::run(pool.exec("TRUNCATE chunks, users, spaces, nodes, versions, journal, "
                               "chunk_refs, conversations, messages, notifications CASCADE"));

    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto root =
        std::filesystem::temp_directory_path() / ("ether-e2e-" + std::to_string(stamp));
    std::filesystem::create_directories(root);
    struct cleanup {
        std::filesystem::path path;
        ~cleanup() {
            std::error_code ec;
            std::filesystem::remove_all(path, ec);
        }
    } cleanup{root};

    stack s{pool, root};

    const auto register_user = [&](const char* name) {
        const auto registered =
            request(s.port, make_request(http::verb::post, "/api/v1/auth/register",
                                         json::serialize(json::object{
                                             {"username", name}, {"password", "correct horse"}})));
        REQUIRE(registered.result_int() == 201);
        const auto login =
            request(s.port, make_request(http::verb::post, "/api/v1/auth/login",
                                         json::serialize(json::object{
                                             {"username", name}, {"password", "correct horse"}})));
        REQUIRE(login.result_int() == 200);
        return std::string{body_json(login).at("token").as_string()};
    };
    const auto sender_token = register_user("push-sender");
    const auto peer_token = register_user("push-peer");

    // A conversation with both users, so the chat trigger has a member set.
    const auto peer_id = [&] {
        const auto me = request(s.port, authorized(http::verb::get, "/api/v1/me", peer_token));
        REQUIRE(me.result_int() == 200);
        return std::string{body_json(me).at("id").as_string()};
    }();
    const auto sender_id = [&] {
        const auto me = request(s.port, authorized(http::verb::get, "/api/v1/me", sender_token));
        REQUIRE(me.result_int() == 200);
        return std::string{body_json(me).at("id").as_string()};
    }();
    const auto convo = ether::test::run(pool.query(
        "WITH c AS (INSERT INTO conversations (created_by) VALUES ($1::uuid) RETURNING id) "
        "INSERT INTO conversation_members (conversation_id, user_id) "
        "SELECT c.id, m FROM c, unnest(ARRAY[$1::uuid, $2::uuid]) m RETURNING conversation_id",
        {sender_id, peer_id}));

    // The peer watches the personal channel (no space param); the sender
    // writes a message row, which fires the chat trigger. The "ready" frame
    // guards the subscribe race: the server's reader only exists after the
    // hub subscription, so seeing it consumed means pushes can't be missed.
    std::string chat_frame;
    std::string notif_frame;
    net::io_context ws_io;
    std::thread watcher([&] {
        try {
            tcp::resolver resolver{ws_io};
            tcp::socket socket{ws_io};
            net::connect(socket, resolver.resolve("127.0.0.1", s.port));
            beast::websocket::stream<tcp::socket> ws{std::move(socket)};
            ws.handshake("127.0.0.1:" + s.port, "/api/v1/events?token=" + peer_token);
            ws.write(net::buffer(std::string{"ready"}));
            beast::flat_buffer buffer;
            ws.read(buffer); // chat ping
            chat_frame = beast::buffers_to_string(buffer.data());
            buffer.clear();  // read() leaves pipelined leftovers in the buffer
            ws.read(buffer); // notification ping (kind 'message' insert)
            notif_frame = beast::buffers_to_string(buffer.data());
        } catch (const std::exception&) {
            if (chat_frame.empty()) {
                chat_frame = "error";
            }
        }
    });
    std::this_thread::sleep_for(std::chrono::milliseconds{150});

    REQUIRE(convo.rows.size() >= 1);
    const std::string convo_id{*convo.rows[0].cells[0]};
    (void)ether::test::run(pool.query("INSERT INTO messages (conversation_id, sender_id, body) "
                                      "VALUES ($1::uuid, $2::uuid, 'hello')",
                                      {convo_id, sender_id}));
    (void)ether::test::run(pool.query("INSERT INTO notifications (user_id, kind, title, body, "
                                      "link) VALUES ($1::uuid, 'message', 't', 'b', '')",
                                      {peer_id}));

    watcher.join();
    REQUIRE(chat_frame != "error");
    CHECK(json::parse(chat_frame).as_object().at("chat").as_bool());
    CHECK(json::parse(notif_frame).as_object().at("notif").as_bool());
}

TEST_CASE("chunk batch ingest: probe, bulk store, verification") {
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.migrate(db::embedded_migrations()));
    ether::test::run(pool.exec("TRUNCATE chunks, users, spaces, nodes, versions, journal, "
                               "chunk_refs, shares, grants, groups, group_members CASCADE"));

    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto root =
        std::filesystem::temp_directory_path() / ("ether-batch-" + std::to_string(stamp));
    std::filesystem::create_directories(root);
    struct cleanup {
        std::filesystem::path path;
        ~cleanup() {
            std::error_code ec;
            std::filesystem::remove_all(path, ec);
        }
    } cleanup{root};

    stack s{pool, root};

    const auto registered =
        request(s.port, make_request(http::verb::post, "/api/v1/auth/register",
                                     json::serialize(json::object{{"username", "batcher"},
                                                                  {"password", "correct horse"}})));
    REQUIRE(registered.result_int() == 201);
    const auto login =
        request(s.port, make_request(http::verb::post, "/api/v1/auth/login",
                                     json::serialize(json::object{{"username", "batcher"},
                                                                  {"password", "correct horse"}})));
    REQUIRE(login.result_int() == 200);
    const auto token = std::string{body_json(login).at("token").as_string()};

    const auto chunk1 = make_random(2000, 11);
    const auto chunk2 = make_random(2000, 12);
    const auto hex1 = ether::store::hash_hex(chunk1);
    const auto hex2 = ether::store::hash_hex(chunk2);
    const std::string hex_fake(64, 'a'); // valid shape, never stored

    const auto probe = [&](const std::vector<std::string>& hashes) {
        json::array arr;
        for (const auto& hash : hashes) {
            arr.emplace_back(hash);
        }
        return request(s.port,
                       authorized(http::verb::post, "/api/v1/chunks/exists", token,
                                  json::serialize(json::object{{"hashes", std::move(arr)}})));
    };
    const auto missing_of = [](const body_response& res) {
        std::vector<std::string> out;
        for (const auto& hash : body_json(res).at("missing").as_array()) {
            out.emplace_back(std::string{hash.as_string()});
        }
        return out;
    };

    // Nothing stored yet: the probe reports every hash missing.
    {
        const auto res = probe({hex1, hex2, hex_fake});
        REQUIRE(res.result_int() == 200);
        REQUIRE(missing_of(res).size() == 3);
    }

    // Frame the batch: u32_le len | 32 raw hash bytes | compressed payload.
    const auto frame = [&](const std::string& hex, const std::vector<std::byte>& payload) {
        std::vector<std::byte> out;
        const auto put_u32 = [&out](std::uint32_t value) {
            out.push_back(static_cast<std::byte>(value & 0xffu));
            out.push_back(static_cast<std::byte>((value >> 8) & 0xffu));
            out.push_back(static_cast<std::byte>((value >> 16) & 0xffu));
            out.push_back(static_cast<std::byte>((value >> 24) & 0xffu));
        };
        put_u32(static_cast<std::uint32_t>(payload.size()));
        const auto digest = ether::store::from_hex(hex);
        out.insert(out.end(), digest.begin(), digest.end());
        out.insert(out.end(), payload.begin(), payload.end());
        return out;
    };
    const auto post_batch = [&](const std::vector<std::byte>& body) {
        body_request batch = make_request(http::verb::post, "/api/v1/chunks/batch");
        batch.set(http::field::authorization, "Bearer " + token);
        batch.set(http::field::content_type, "application/octet-stream");
        batch.body().assign(reinterpret_cast<const char*>(body.data()),
                            static_cast<std::streamsize>(body.size()));
        batch.prepare_payload();
        return request(s.port, batch);
    };

    std::vector<std::byte> body = frame(hex1, ether::store::zstd_compress(chunk1, 3));
    const auto framed2 = frame(hex2, ether::store::zstd_compress(chunk2, 3));
    body.insert(body.end(), framed2.begin(), framed2.end());
    REQUIRE(post_batch(body).result_int() == 204);

    // Everything real is stored; only the fabricated hash is missing.
    {
        const auto res = probe({hex1, hex2, hex_fake});
        REQUIRE(res.result_int() == 200);
        const auto missing = missing_of(res);
        REQUIRE(missing.size() == 1);
        REQUIRE(missing[0] == hex_fake);
    }
    // Re-ingesting the same batch is a no-op: existing objects are kept and
    // the rows conflict-skip, and the probe still reports only the fake.
    REQUIRE(post_batch(body).result_int() == 204);
    {
        const auto res = probe({hex1, hex2, hex_fake});
        REQUIRE(res.result_int() == 200);
        const auto missing = missing_of(res);
        REQUIRE(missing.size() == 1);
        REQUIRE(missing[0] == hex_fake);
    }

    // A lying hash rejects the whole batch instead of half-committing it.
    REQUIRE(post_batch(frame(hex2, ether::store::zstd_compress(chunk1, 3))).result_int() == 422);

    // Truncated framing is a client bug, rejected as a bad request.
    {
        std::vector<std::byte> truncated(body.begin(), body.begin() + 10);
        REQUIRE(post_batch(truncated).result_int() == 400);
    }
}
