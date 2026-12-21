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
#include <ether/sync/repo.hpp>
#include <ether/sync/routes.hpp>
#include <ether/sync/zip.hpp>
#include <zlib.h>

#include "image_fixture.hpp"
#include "support.hpp"

namespace db = ether::db;
namespace zip = ether::sync::zip;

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

struct native_stack {
    ether::http::registry metrics;
    ether::http::router api;
    ether::http::ws_hub hub;
    ether::store::store storage;
    net::io_context io;
    std::unique_ptr<ether::http::server> server;
    std::thread runner;
    std::string port;

    native_stack(db::pool& pool, const std::filesystem::path& store_root)
        : storage(ether::store::storage_params{.root = store_root,
                                               .zstd_level = 3,
                                               .encryption = true,
                                               .chunking = {64 * 1024, 128 * 1024, 512 * 1024}},
                  pool) {
        ether::test::run(storage.open());
        etherd::wire_api_routes(api, pool, {.time_cost = 1, .memory_kib = 8192, .parallelism = 1});
        ether::sync::wire_sync_routes(api, pool, storage);
        ether::sync::wire_wopi_routes(api, pool, storage, "", "", "");
        ether::http::ws_config events_ws = ether::sync::make_ws_config(pool);
        server = std::make_unique<ether::http::server>(
            io, ether::http::server::endpoint{"127.0.0.1", 0}, api, metrics, std::nullopt, &hub,
            &events_ws, 9 * 1024 * 1024);
        port = std::to_string(server->port());
        server->start();
        runner = std::thread{[this] { io.run(); }};
    }

    ~native_stack() {
        server->stop();
        io.stop();
        if (runner.joinable()) {
            runner.join();
        }
    }
};

// Like send(), but with an explicit content type (binary uploads).
body_response send_raw(const std::string& port, http::verb method, std::string target,
                       const std::string& token, std::string body,
                       const std::string& content_type) {
    body_request req{method, std::move(target), 11};
    if (!token.empty()) {
        req.set(http::field::authorization, "Bearer " + token);
    }
    req.set(http::field::content_type, content_type);
    req.body() = std::move(body);
    req.prepare_payload();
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

// Like send(), but with arbitrary headers — the WOPI protocol lives on
// X-WOPI-Override / X-WOPI-Lock headers and query-string tokens.
body_response send_with_headers(const std::string& port, http::verb method, std::string target,
                                const std::map<std::string, std::string>& headers,
                                std::string body = {}) {
    body_request req{method, std::move(target), 11};
    for (const auto& [name, value] : headers) {
        req.set(name, value);
    }
    if (!body.empty()) {
        req.set(http::field::content_type, "application/octet-stream");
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

// Uploads raw bytes through the browser path (plaintext chunk + manifest).
std::string upload_file(const std::string& port, const std::string& token, const std::string& sid,
                        const std::string& name, const std::vector<std::byte>& bytes) {
    body_request chunk_req{http::verb::post, "/api/v1/chunks", 11};
    chunk_req.set(http::field::authorization, "Bearer " + token);
    chunk_req.body().assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    chunk_req.prepare_payload();
    net::io_context io;
    beast::tcp_stream stream{io};
    stream.connect(net::ip::tcp::resolver{io}.resolve("127.0.0.1", port));
    http::write(stream, chunk_req);
    beast::flat_buffer buffer;
    body_response chunk_res;
    http::read(stream, buffer, chunk_res);
    boost::system::error_code ec;
    stream.socket().shutdown(net::ip::tcp::socket::shutdown_both, ec);
    REQUIRE(chunk_res.result_int() == 200);
    const std::string hash =
        std::string{json::parse(chunk_res.body()).as_object().at("hash").as_string()};

    const auto created = send(
        port, http::verb::post, "/api/v1/spaces/" + sid + "/nodes", token,
        json::serialize(json::object{
            {"name", name},
            {"kind", "file"},
            {"size", static_cast<std::int64_t>(bytes.size())},
            {"chunks", json::array{json::object{{"hash", hash},
                                                {"size", static_cast<std::int64_t>(bytes.size())},
                                                {"offset", 0}}}},
        }));
    REQUIRE(created.result_int() == 201);
    return std::string{
        json::parse(created.body()).as_object().at("node").as_object().at("id").as_string()};
}

// Real ECDH P-256 SPKI DER, base64: the identity route enforces the fixed
// 91-byte shape. Blobs stay opaque; crypto is pinned in client_crypto_test.
constexpr std::string_view kSpkiA =
    "MFkwEwYHKoZIzj0CAQYIKoZIzj0DAQcDQgAEF5ntWIesiR3toOnn+vo1vdDQRp3Ld+yecWKmMCKB1XWPd9fUB2zaKF"
    "+AxCnNBSJHu77TSY0cqfeRTHBu3+yXUQ==";
constexpr std::string_view kSpkiB =
    "MFkwEwYHKoZIzj0CAQYIKoZIzj0DAQcDQgAEFnRdyuKzQbi+mcfhKbHDNhuFmKsxJct2kxQwlMoV0ZIRVhYXirMXUQ7"
    "mttQUIrR1pskkylabINTjjdB8QQAYYQ==";
constexpr std::string_view kSpkiC =
    "MFkwEwYHKoZIzj0CAQYIKoZIzj0DAQcDQgAEDepfgnSaNWVnVAyu1Ox7sNnjfyEolbVpjYhYU/QMe/Zy879cCIJV9j1"
    "ew0jVE+k1Tz23BS8YrRldupEb3vW74Q==";

// Builds an in-memory stored zip for bundle import fixtures.
std::string make_zip(const std::vector<std::pair<std::string, std::string>>& entries) {
    zip::writer w;
    std::string out;
    for (const auto& [name, data] : entries) {
        const auto bytes = w.add(name, std::string_view{data});
        out.append(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    }
    const auto tail = w.finish();
    out.append(reinterpret_cast<const char*>(tail.data()), tail.size());
    return out;
}

// Builds a zip mixing stored entries with DEFLATE (method 8) ones — the
// shape third-party recipe exports actually arrive in (recipya compresses).
std::string make_zip_mixed(const std::vector<std::pair<std::string, std::string>>& stored,
                           const std::vector<std::pair<std::string, std::string>>& deflated) {
    struct done_entry {
        std::string name;
        std::uint32_t crc;
        std::uint64_t offset;
        std::uint32_t csize;
        std::uint32_t usize;
        std::uint16_t method;
    };
    std::vector<done_entry> recs;
    std::string out;
    const auto put16 = [&out](std::uint16_t v) {
        out += static_cast<char>(v & 0xFF);
        out += static_cast<char>((v >> 8) & 0xFF);
    };
    const auto put32 = [&out](std::uint32_t v) {
        for (int i = 0; i < 4; ++i) {
            out += static_cast<char>((v >> (8 * i)) & 0xFF);
        }
    };
    const auto emit_local = [&](const std::string& name, std::string_view data,
                                std::uint16_t method, std::uint32_t crc, std::uint32_t csize,
                                std::uint32_t usize) {
        recs.push_back({name, crc, out.size(), csize, usize, method});
        // Same header layout as zip::writer::add — 26 bytes after the magic.
        put32(0x04034b50);
        put16(20); // version needed
        put16(0);  // flags
        put16(method);
        put16(0);    // time
        put16(0x21); // date (1980-01-01)
        put32(crc);
        put32(csize);
        put32(static_cast<std::uint32_t>(data.size()));
        put16(static_cast<std::uint16_t>(name.size()));
        put16(0); // extra length
        out += name;
        out.append(data.data(), data.size());
    };
    for (const auto& [name, data] : stored) {
        emit_local(
            name, data, 0,
            zip::crc32(std::span{reinterpret_cast<const std::byte*>(data.data()), data.size()}),
            static_cast<std::uint32_t>(data.size()), static_cast<std::uint32_t>(data.size()));
    }
    z_stream strm{};
    for (const auto& [name, data] : deflated) {
        std::string comp;
        if (deflateInit2(&strm, 9, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
            throw std::runtime_error("deflate init failed");
        }
        strm.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(data.data()));
        strm.avail_in = static_cast<uInt>(data.size());
        char buf[4096];
        int rc = 0;
        do {
            strm.next_out = reinterpret_cast<Bytef*>(buf);
            strm.avail_out = sizeof(buf);
            rc = deflate(&strm, Z_FINISH);
            comp.append(buf, sizeof(buf) - strm.avail_out);
        } while (rc != Z_STREAM_END);
        deflateEnd(&strm);
        emit_local(
            name, comp, 8,
            zip::crc32(std::span{reinterpret_cast<const std::byte*>(data.data()), data.size()}),
            static_cast<std::uint32_t>(comp.size()), static_cast<std::uint32_t>(data.size()));
    }
    const std::size_t cd_start = out.size();
    for (const auto& r : recs) {
        put32(0x02014b50);
        put16(20); // version made by
        put16(20); // version needed
        put16(0);  // flags
        put16(r.method);
        put16(0);    // time
        put16(0x21); // date (1980-01-01)
        put32(r.crc);
        put32(r.csize);
        put32(r.usize);
        put16(static_cast<std::uint16_t>(r.name.size()));
        put16(0); // extra
        put16(0); // comment
        put16(0); // disk
        put16(0); // internal attrs
        put32(0); // external attrs
        put32(static_cast<std::uint32_t>(r.offset));
        out += r.name;
    }
    const std::size_t cd_size = out.size() - cd_start;
    put32(0x06054b50);
    put16(0);
    put16(0);
    put16(static_cast<std::uint16_t>(recs.size()));
    put16(static_cast<std::uint16_t>(recs.size()));
    put32(static_cast<std::uint32_t>(cd_size));
    put32(static_cast<std::uint32_t>(cd_start));
    put16(0);
    return out;
}

} // namespace

TEST_CASE("native spaces: board with markdown, gallery with photo metadata") {
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.migrate(db::embedded_migrations()));
    ether::test::run(pool.exec("TRUNCATE chunks, users, spaces, nodes, versions, journal, "
                               "chunk_refs, shares, grants, groups, group_members, "
                               "board_posts, photo_meta, photo_thumbnails, audit_log, "
                               "contacts, wopi_tokens, wopi_locks, settings CASCADE"));
    ether::test::run(
        pool.exec("INSERT INTO settings (key, value) VALUES ('space_grace_days', '30'::jsonb)"));
    temp_dir store{"ether-native-"};
    native_stack s{pool, store.path};

    REQUIRE(send(s.port, http::verb::post, "/api/v1/auth/register", "",
                 json::serialize(json::object{{"username", "ana"}, {"password", "native pass 1"}}))
                .result_int() == 201);
    std::string token = login_token(s.port, "ana", "native pass 1");
    REQUIRE(!token.empty());

    SECTION("deleting a group drops its grants, not the spaces") {
        REQUIRE(
            send(s.port, http::verb::post, "/api/v1/auth/register", "",
                 json::serialize(json::object{{"username", "gil"}, {"password", "native pass 3"}}))
                .result_int() == 201);
        const std::string gil = login_token(s.port, "gil", "native pass 3");
        REQUIRE(!gil.empty());
        const std::string gid =
            std::string{json::parse(send(s.port, http::verb::post, "/api/v1/groups", token,
                                         json::serialize(json::object{{"name", "Pals"}}))
                                        .body())
                            .as_object()
                            .at("id")
                            .as_string()};
        REQUIRE(send(s.port, http::verb::post, "/api/v1/groups/" + gid + "/members", token,
                     json::serialize(json::object{{"username", "gil"}}))
                    .result_int() == 201);
        const std::string sid = std::string{
            json::parse(send(s.port, http::verb::post, "/api/v1/spaces", token,
                             json::serialize(json::object{{"name", "Grouped"}, {"kind", "files"}}))
                            .body())
                .as_object()
                .at("id")
                .as_string()};
        REQUIRE(send(s.port, http::verb::post, "/api/v1/grants", token,
                     json::serialize(json::object{{"space_id", sid},
                                                  {"principal_type", "group"},
                                                  {"principal", gid},
                                                  {"role", "viewer"}}))
                    .result_int() == 201);
        REQUIRE(json::parse(send(s.port, http::verb::get, "/api/v1/shared-with-me", gil).body())
                    .as_array()
                    .size() == 1);
        // The owner's own listing files the space under the group.
        const auto filed =
            json::parse(send(s.port, http::verb::get, "/api/v1/spaces", token).body())
                .as_array()
                .at(0)
                .as_object()
                .at("groups")
                .as_array();
        REQUIRE(filed.size() == 1);
        CHECK(filed.at(0).as_string() == "Pals");
        // Deleting the group removes its grants; the space itself survives.
        REQUIRE(send(s.port, http::verb::delete_, "/api/v1/groups/" + gid, token).result_int() ==
                204);
        CHECK(json::parse(send(s.port, http::verb::get, "/api/v1/shared-with-me", gil).body())
                  .as_array()
                  .empty());
        // ...and the space files back into the owner's own list.
        CHECK(json::parse(send(s.port, http::verb::get, "/api/v1/spaces", token).body())
                  .as_array()
                  .at(0)
                  .as_object()
                  .at("groups")
                  .as_array()
                  .empty());
        const auto grants =
            json::parse(
                send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/grants", token).body())
                .as_array();
        CHECK(grants.empty());
        CHECK(send(s.port, http::verb::get, "/api/v1/spaces/" + sid, token).result_int() == 200);
    }

    SECTION("space kinds are a closed native set") {
        for (const char* kind :
             {"files", "gallery", "board", "calendar", "recipe", "office", "contacts"}) {
            CAPTURE(kind);
            REQUIRE(send(s.port, http::verb::post, "/api/v1/spaces", token,
                         json::serialize(json::object{{"name", "Ok"}, {"kind", kind}}))
                        .result_int() == 201);
        }
        CHECK(send(s.port, http::verb::post, "/api/v1/spaces", token,
                   json::serialize(json::object{{"name", "Nope"}, {"kind", "recipes"}}))
                  .result_int() == 400);

        // Owners can rename a space; grantees and strangers cannot.
        const std::string sid =
            std::string{json::parse(send(s.port, http::verb::get, "/api/v1/spaces", token).body())
                            .as_array()
                            .at(0)
                            .as_object()
                            .at("id")
                            .as_string()};
        const auto renamed = send(s.port, http::verb::patch, "/api/v1/spaces/" + sid, token,
                                  json::serialize(json::object{{"name", "Renamed"}}));
        REQUIRE(renamed.result_int() == 200);
        CHECK(json::parse(renamed.body()).as_object().at("name").as_string() == "Renamed");
        CHECK(send(s.port, http::verb::patch, "/api/v1/spaces/" + sid, token,
                   json::serialize(json::object{{"name", "bad/name"}}))
                  .result_int() == 400);
    }

    SECTION("trash: bulk purge and restore") {
        const auto made = send(s.port, http::verb::post, "/api/v1/spaces", token,
                               json::serialize(json::object{{"name", "bulk-trash"}}));
        REQUIRE(made.result_int() == 201);
        const std::string sid =
            std::string{json::parse(made.body()).as_object().at("id").as_string()};
        const auto upload = [&](const char* name) {
            return upload_file(s.port, token, sid, name,
                               std::vector<std::byte>(32, std::byte{'y'}));
        };
        const std::string f1 = upload("f1.bin");
        const std::string f2 = upload("f2.bin");
        const std::string f3 = upload("f3.bin");
        constexpr const char* kMissing = "00000000-0000-0000-0000-000000000000";
        const auto trash = [&](const std::string& id) {
            return send(s.port, http::verb::delete_, "/api/v1/nodes/" + id, token);
        };
        const auto trash_count = [&]() {
            return json::parse(send(s.port, http::verb::get, "/api/v1/trash", token).body())
                .as_array()
                .size();
        };

        REQUIRE(trash(f1).result_int() == 204);
        REQUIRE(trash(f2).result_int() == 204);
        CHECK(trash_count() == 2);

        // Malformed requests are refused whole.
        CHECK(send(s.port, http::verb::post, "/api/v1/trash/purge", token,
                   json::serialize(json::object{{"ids", json::array{}}}))
                  .result_int() == 400);
        CHECK(send(s.port, http::verb::post, "/api/v1/trash/purge", token,
                   json::serialize(json::object{{"ids", "f1"}}))
                  .result_int() == 400);

        // Bulk restore skips the bad id and reports it; f1 comes back to root.
        const auto restored =
            send(s.port, http::verb::post, "/api/v1/trash/restore", token,
                 json::serialize(json::object{{"ids", json::array{f1, kMissing}}}));
        REQUIRE(restored.result_int() == 200);
        const auto restore_body = json::parse(restored.body()).as_object();
        CHECK(restore_body.at("restored").as_int64() == 1);
        REQUIRE(restore_body.at("failed").as_array().size() == 1);
        CHECK(restore_body.at("failed").as_array().at(0).as_object().at("id").as_string() ==
              kMissing);
        CHECK(trash_count() == 1);
        const auto root_rows =
            json::parse(send(s.port, http::verb::get,
                             "/api/v1/spaces/" + sid + "/nodes?parent_id=root", token)
                            .body())
                .as_array();
        bool f1_back = false;
        for (const auto& row : root_rows) {
            if (row.as_object().at("id").as_string() == f1)
                f1_back = true;
        }
        CHECK(f1_back);

        // Bulk purge takes the live ids and the trash, collects the dead one.
        REQUIRE(trash(f1).result_int() == 204);
        REQUIRE(trash(f3).result_int() == 204);
        const auto purged =
            send(s.port, http::verb::post, "/api/v1/trash/purge", token,
                 json::serialize(json::object{{"ids", json::array{f1, f2, f3, kMissing}}}));
        REQUIRE(purged.result_int() == 200);
        const auto purge_body = json::parse(purged.body()).as_object();
        CHECK(purge_body.at("purged").as_int64() == 3);
        REQUIRE(purge_body.at("failed").as_array().size() == 1);
        CHECK(purge_body.at("failed").as_array().at(0).as_object().at("id").as_string() ==
              kMissing);
        CHECK(trash_count() == 0);
        // Gone means gone: the purged file's node is not found any more.
        CHECK(send(s.port, http::verb::get, "/api/v1/nodes/" + f2, token).result_int() == 404);
    }

    SECTION("nodes: rename, move and empty PATCH rules") {
        const auto made = send(s.port, http::verb::post, "/api/v1/spaces", token,
                               json::serialize(json::object{{"name", "patched"}}));
        REQUIRE(made.result_int() == 201);
        const std::string sid =
            std::string{json::parse(made.body()).as_object().at("id").as_string()};
        const std::string nid =
            upload_file(s.port, token, sid, "a.bin", std::vector<std::byte>(64, std::byte{'x'}));
        const auto dir = send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/nodes", token,
                              json::serialize(json::object{{"name", "d"}, {"kind", "dir"}}));
        REQUIRE(dir.result_int() == 201);
        const std::string dir_id =
            std::string{json::parse(dir.body()).as_object().at("id").as_string()};

        const auto renamed = send(s.port, http::verb::patch, "/api/v1/nodes/" + nid, token,
                                  json::serialize(json::object{{"name", "b.bin"}}));
        REQUIRE(renamed.result_int() == 200);
        CHECK(json::parse(renamed.body()).as_object().at("name").as_string() == "b.bin");
        CHECK(send(s.port, http::verb::patch, "/api/v1/nodes/" + nid, token,
                   json::serialize(json::object{{"name", "bad/name"}}))
                  .result_int() == 400);

        const auto moved = send(s.port, http::verb::patch, "/api/v1/nodes/" + nid, token,
                                json::serialize(json::object{{"parent_id", dir_id}}));
        REQUIRE(moved.result_int() == 200);
        CHECK(json::parse(moved.body()).as_object().at("parent_id").as_string() == dir_id);
        const auto rooted = send(s.port, http::verb::patch, "/api/v1/nodes/" + nid, token,
                                 json::serialize(json::object{{"parent_id", nullptr}}));
        REQUIRE(rooted.result_int() == 200);
        CHECK(json::parse(rooted.body()).as_object().at("parent_id").is_null());

        // Nothing to change is a client error, not an empty node JSON.
        CHECK(send(s.port, http::verb::patch, "/api/v1/nodes/" + nid, token,
                   json::serialize(json::object{}))
                  .result_int() == 400);
        CHECK(send(s.port, http::verb::patch, "/api/v1/nodes/" + nid, "",
                   json::serialize(json::object{{"name", "steal"}}))
                  .result_int() == 401);
    }

    SECTION("board: threads, markdown replies and delete rules") {
        const auto created =
            send(s.port, http::verb::post, "/api/v1/spaces", token,
                 json::serialize(json::object{{"name", "Talk"}, {"kind", "board"}}));
        REQUIRE(created.result_int() == 201);
        const std::string sid =
            std::string{json::parse(created.body()).as_object().at("id").as_string()};

        // Threads need a title; bodies carry rich HTML verbatim.
        CHECK(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/posts", token,
                   json::serialize(json::object{{"body", "no title"}}))
                  .result_int() == 400);
        const auto thread = send(
            s.port, http::verb::post, "/api/v1/spaces/" + sid + "/posts", token,
            json::serialize(json::object{
                {"title", "Release plan"},
                {"body", "<p><b>bold</b> plan with <code>code</code></p><ul><li>one</li></ul>"}}));
        REQUIRE(thread.result_int() == 201);
        const auto thread_obj = json::parse(thread.body()).as_object();
        CHECK(thread_obj.at("body").as_string().find("<b>bold</b>") != std::string::npos);
        const std::string tid = std::string{thread_obj.at("id").as_string()};

        // A second user with a viewer grant can read but not post.
        REQUIRE(
            send(s.port, http::verb::post, "/api/v1/auth/register", "",
                 json::serialize(json::object{{"username", "ivy"}, {"password", "native pass 2"}}))
                .result_int() == 201);
        const std::string ivy = login_token(s.port, "ivy", "native pass 2");
        REQUIRE(!ivy.empty());
        REQUIRE(send(s.port, http::verb::post, "/api/v1/grants", token,
                     json::serialize(json::object{{"space_id", sid},
                                                  {"principal_type", "user"},
                                                  {"principal", "ivy"},
                                                  {"role", "viewer"}}))
                    .result_int() == 201);
        CHECK(send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/posts", ivy).result_int() ==
              200);
        CHECK(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/posts", ivy,
                   json::serialize(json::object{{"title", "x"}, {"body", "y"}}))
                  .result_int() == 403);

        // Promoted to editor: replies attach to threads, not to replies.
        ether::test::run(pool.exec("UPDATE grants SET role = 'editor' WHERE principal_id = "
                                   "(SELECT id FROM users WHERE username = 'ivy')"));
        REQUIRE(
            send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/posts", ivy,
                 json::serialize(json::object{
                     {"body", "<blockquote>quoting <b>you</b></blockquote>"}, {"parent_id", tid}}))
                .result_int() == 201);
        CHECK(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/posts", ivy,
                   json::serialize(json::object{
                       {"body", "bad"}, {"parent_id", "00000000-0000-0000-0000-000000000000"}}))
                  .result_int() == 400);

        const auto listed =
            send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/posts", token);
        REQUIRE(listed.result_int() == 200);
        const auto rows = json::parse(listed.body()).as_array();
        REQUIRE(rows.size() == 2);
        int replies = 0;
        for (const auto& row : rows) {
            CHECK(row.as_object().at("can_delete").as_bool());
            if (row.as_object().at("parent_id").is_string()) {
                ++replies;
                CHECK(row.as_object().at("author").as_string() == "ivy");
            }
        }
        CHECK(replies == 1);

        // Board notifications are per-space and default off: ivy saw nothing
        // from the first thread; enabling the space delivers the next one.
        {
            const auto board_notes = [&](const std::string& who) {
                int seen = 0;
                for (const auto& note :
                     json::parse(send(s.port, http::verb::get, "/api/v1/notifications", who).body())
                         .as_array()) {
                    if (note.as_object().at("kind").as_string() == "board") {
                        seen += 1;
                    }
                }
                return seen;
            };
            CHECK(board_notes(ivy) == 0);
            REQUIRE(send(s.port, http::verb::put, "/api/v1/notifications/prefs", ivy,
                         json::serialize(json::object{{"space_id", sid}, {"enabled", true}}))
                        .result_int() == 200);
            const auto second =
                send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/posts", token,
                     json::serialize(
                         json::object{{"title", "Second thread"}, {"body", "<p>more news</p>"}}));
            REQUIRE(second.result_int() == 201);
            CHECK(board_notes(ivy) == 1);
            // The extra thread goes away so the later empty-listing check holds.
            const std::string second_id =
                std::string{json::parse(second.body()).as_object().at("id").as_string()};
            REQUIRE(send(s.port, http::verb::delete_,
                         "/api/v1/spaces/" + sid + "/posts/" + second_id, token)
                        .result_int() == 204);
        }

        const auto ivy_listed =
            send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/posts", ivy);
        REQUIRE(ivy_listed.result_int() == 200);
        for (const auto& row : json::parse(ivy_listed.body()).as_array()) {
            const auto& obj = row.as_object();
            CHECK(obj.at("can_delete").as_bool() == (obj.at("author").as_string() == "ivy"));
            CHECK(obj.at("can_edit").as_bool() == (obj.at("author").as_string() == "ivy"));
        }

        // Editing is the author's alone: even the space owner may not rewrite
        // someone else's words; the author's edit stamps edited_at.
        std::string reply_id;
        for (const auto& row :
             json::parse(
                 send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/posts", token).body())
                 .as_array()) {
            const auto& obj = row.as_object();
            if (obj.at("parent_id").is_string()) {
                reply_id = std::string{obj.at("id").as_string()};
            }
        }
        const auto patched =
            send(s.port, http::verb::patch, "/api/v1/spaces/" + sid + "/posts/" + reply_id, ivy,
                 json::serialize(json::object{{"body", "<p>quoting <b>you</b>, amended</p>"}}));
        REQUIRE(patched.result_int() == 200);
        const auto patched_obj = json::parse(patched.body()).as_object();
        CHECK(patched_obj.at("body").as_string().find("amended") != std::string::npos);
        CHECK(patched_obj.at("edited_at").is_string());
        CHECK(send(s.port, http::verb::patch, "/api/v1/spaces/" + sid + "/posts/" + reply_id, token,
                   json::serialize(json::object{{"body", "<p>hijacked</p>"}}))
                  .result_int() == 403);
        CHECK(send(s.port, http::verb::patch,
                   "/api/v1/spaces/" + sid + "/posts/00000000-0000-0000-0000-000000000000", ivy,
                   json::serialize(json::object{{"body", "<p>x</p>"}}))
                  .result_int() == 404);

        // Pinning is the board owner's privilege: a member cannot pin, a
        // reply cannot carry a pin, a pinned thread floats above older
        // threads, and unpinning restores the ordinary order.
        const auto pin_state = [&](const std::string& who) {
            bool any_pinned = false;
            for (const auto& row :
                 json::parse(
                     send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/posts", who).body())
                     .as_array()) {
                if (row.as_object().at("pinned_at").is_string()) {
                    any_pinned = true;
                }
            }
            return any_pinned;
        };
        CHECK(send(s.port, http::verb::post,
                   "/api/v1/spaces/" + sid + "/posts/" + reply_id + "/pin", token,
                   json::serialize(json::object{{"pinned", true}}))
                  .result_int() == 400);
        CHECK(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/posts/" + tid + "/pin",
                   ivy, json::serialize(json::object{{"pinned", true}}))
                  .result_int() == 403);
        const auto third = send(
            s.port, http::verb::post, "/api/v1/spaces/" + sid + "/posts", token,
            json::serialize(json::object{{"title", "Pinned notice"}, {"body", "<p>read me</p>"}}));
        REQUIRE(third.result_int() == 201);
        const std::string third_id =
            std::string{json::parse(third.body()).as_object().at("id").as_string()};
        CHECK(pin_state(token) == false);
        REQUIRE(send(s.port, http::verb::post,
                     "/api/v1/spaces/" + sid + "/posts/" + third_id + "/pin", token,
                     json::serialize(json::object{{"pinned", true}}))
                    .result_int() == 200);
        CHECK(pin_state(token) == true);
        {
            const auto list_now = json::parse(
                send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/posts", token).body());
            bool first_thread = true;
            for (const auto& row : list_now.as_array()) {
                const auto& obj = row.as_object();
                CHECK(obj.at("can_pin").as_bool() == (obj.at("author").as_string() != "ivy"));
                if (!obj.at("parent_id").is_string()) {
                    CHECK(first_thread == (obj.at("id").as_string() == third_id));
                    first_thread = false;
                }
            }
        }
        REQUIRE(send(s.port, http::verb::post,
                     "/api/v1/spaces/" + sid + "/posts/" + third_id + "/pin", token,
                     json::serialize(json::object{{"pinned", false}}))
                    .result_int() == 200);
        CHECK(pin_state(token) == false);
        // Cleanup keeps the later empty-listing checks intact.
        REQUIRE(
            send(s.port, http::verb::delete_, "/api/v1/spaces/" + sid + "/posts/" + third_id, token)
                .result_int() == 204);

        // Categories: two levels (category → sub, never deeper), managed by
        // the board's owner alone; members only file threads into them.
        CHECK(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/board-categories", ivy,
                   json::serialize(json::object{{"name", "Ivy's"}}))
                  .result_int() == 403);
        REQUIRE(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/board-categories", token,
                     json::serialize(json::object{{"name", "Projects"}}))
                    .result_int() == 201);
        const auto cats_now = json::parse(send(s.port, http::verb::get,
                                               "/api/v1/spaces/" + sid + "/board-categories", token)
                                              .body())
                                  .as_object();
        REQUIRE(cats_now.at("categories").as_array().size() == 1);
        CHECK(cats_now.at("can_manage").as_bool() == true);
        const std::string projects_id = std::string{
            cats_now.at("categories").as_array().at(0).as_object().at("id").as_string()};
        CHECK(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/board-categories", token,
                   json::serialize(json::object{{"name", ""}}))
                  .result_int() == 400);
        REQUIRE(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/board-categories", token,
                     json::serialize(json::object{{"name", "Garden"}, {"parent_id", projects_id}}))
                    .result_int() == 201);
        std::string garden_id;
        {
            const auto listed_cats = json::parse(
                send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/board-categories", ivy)
                    .body());
            const auto& list = listed_cats.as_object().at("categories").as_array();
            REQUIRE(list.size() == 2);
            CHECK(listed_cats.as_object().at("can_manage").as_bool() == false);
            for (const auto& cat : list) {
                const auto& obj = cat.as_object();
                if (obj.at("name").as_string() == "Garden") {
                    garden_id = std::string{obj.at("id").as_string()};
                    CHECK(obj.at("parent_id").as_string() == projects_id);
                }
            }
            REQUIRE(!garden_id.empty());
        }
        // A sub of a sub is refused: the tree stops at two levels.
        CHECK(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/board-categories", token,
                   json::serialize(json::object{{"name", "Beds"}, {"parent_id", garden_id}}))
                  .result_int() == 400);
        // Renaming is the owner's privilege too; the new name flows through
        // every listing.
        CHECK(send(s.port, http::verb::patch,
                   "/api/v1/spaces/" + sid + "/board-categories/" + projects_id, ivy,
                   json::serialize(json::object{{"name", "Hidden"}}))
                  .result_int() == 403);
        CHECK(send(s.port, http::verb::patch,
                   "/api/v1/spaces/" + sid + "/board-categories/" + projects_id, token,
                   json::serialize(json::object{{"name", ""}}))
                  .result_int() == 400);
        CHECK(
            send(s.port, http::verb::patch,
                 "/api/v1/spaces/" + sid + "/board-categories/00000000-0000-0000-0000-000000000000",
                 token, json::serialize(json::object{{"name", "Nope"}}))
                .result_int() == 404);
        REQUIRE(send(s.port, http::verb::patch,
                     "/api/v1/spaces/" + sid + "/board-categories/" + projects_id, token,
                     json::serialize(json::object{{"name", "Work"}}))
                    .result_int() == 200);
        {
            bool renamed = false;
            for (const auto& cat :
                 json::parse(send(s.port, http::verb::get,
                                  "/api/v1/spaces/" + sid + "/board-categories", token)
                                 .body())
                     .as_object()
                     .at("categories")
                     .as_array()) {
                if (cat.as_object().at("id").as_string() == projects_id) {
                    renamed = cat.as_object().at("name").as_string() == "Work";
                }
            }
            CHECK(renamed);
        }
        // The uncategorized tab is a renameable label, not a category row:
        // 'General' until the owner renames it, and members cannot.
        {
            const auto cats_envelope = json::parse(
                send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/board-categories", token)
                    .body());
            CHECK(cats_envelope.as_object().at("general_label").as_string() == "General");
            CHECK(send(s.port, http::verb::patch, "/api/v1/spaces/" + sid + "/board-general", ivy,
                       json::serialize(json::object{{"name", "Lounge"}}))
                      .result_int() == 403);
            CHECK(send(s.port, http::verb::patch, "/api/v1/spaces/" + sid + "/board-general", token,
                       json::serialize(json::object{{"name", ""}}))
                      .result_int() == 400);
            REQUIRE(send(s.port, http::verb::patch, "/api/v1/spaces/" + sid + "/board-general",
                         token, json::serialize(json::object{{"name", "Hangout"}}))
                        .result_int() == 200);
            const auto relisted = json::parse(
                send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/board-categories", token)
                    .body());
            CHECK(relisted.as_object().at("general_label").as_string() == "Hangout");
        }
        // Threads file into either level; replies never carry a category, and
        // the category must belong to this space.
        const auto garden_thread =
            send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/posts", token,
                 json::serialize(json::object{{"title", "Garden update"},
                                              {"body", "<p>tomatoes</p>"},
                                              {"category_id", garden_id}}));
        REQUIRE(garden_thread.result_int() == 201);
        CHECK(json::parse(garden_thread.body()).as_object().at("category_id").as_string() ==
              garden_id);
        const std::string garden_tid =
            std::string{json::parse(garden_thread.body()).as_object().at("id").as_string()};
        CHECK(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/posts", token,
                   json::serialize(
                       json::object{{"title", "Bad"},
                                    {"body", "<p>x</p>"},
                                    {"category_id", "00000000-0000-0000-0000-000000000000"}}))
                  .result_int() == 400);
        CHECK(
            send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/posts", ivy,
                 json::serialize(json::object{
                     {"body", "<p>re</p>"}, {"parent_id", garden_tid}, {"category_id", garden_id}}))
                .result_int() == 400);
        {
            const auto counts = json::parse(
                send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/board-categories", token)
                    .body());
            for (const auto& cat : counts.as_object().at("categories").as_array()) {
                const auto& obj = cat.as_object();
                CHECK(obj.at("thread_count").as_int64() ==
                      (obj.at("name").as_string() == "Garden" ? 1 : 0));
            }
        }
        // Moving threads between categories is the owner's privilege.
        CHECK(send(s.port, http::verb::post,
                   "/api/v1/spaces/" + sid + "/posts/" + tid + "/category", ivy,
                   json::serialize(json::object{{"category_id", projects_id}}))
                  .result_int() == 403);
        REQUIRE(send(s.port, http::verb::post,
                     "/api/v1/spaces/" + sid + "/posts/" + tid + "/category", token,
                     json::serialize(json::object{{"category_id", projects_id}}))
                    .result_int() == 200);
        {
            const auto counts = json::parse(
                send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/board-categories", token)
                    .body());
            for (const auto& cat : counts.as_object().at("categories").as_array()) {
                const auto& obj = cat.as_object();
                CHECK(obj.at("thread_count").as_int64() == 1);
            }
        }
        // Deleting the parent cascades its sub; filed threads go back to
        // General (category_id null).
        REQUIRE(send(s.port, http::verb::delete_,
                     "/api/v1/spaces/" + sid + "/board-categories/" + projects_id, token)
                    .result_int() == 204);
        {
            const auto after = json::parse(
                send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/board-categories", token)
                    .body());
            CHECK(after.as_object().at("categories").as_array().empty());
            bool garden_general = false;
            for (const auto& row : json::parse(send(s.port, http::verb::get,
                                                    "/api/v1/spaces/" + sid + "/posts", token)
                                                   .body())
                                       .as_array()) {
                if (row.as_object().at("id").as_string() == garden_tid) {
                    garden_general = !row.as_object().at("category_id").is_string();
                }
            }
            CHECK(garden_general);
        }
        REQUIRE(send(s.port, http::verb::delete_, "/api/v1/spaces/" + sid + "/posts/" + garden_tid,
                     token)
                    .result_int() == 204);

        // Locks: the thread's author or the board's owner freezes discussion —
        // no new replies from anyone (the locker included), while authors keep
        // editing their own posts.
        REQUIRE(
            send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/posts", ivy,
                 json::serialize(json::object{{"title", "Ivy's log"}, {"body", "<p>day one</p>"}}))
                .result_int() == 201);
        std::string ivy_log;
        for (const auto& row :
             json::parse(
                 send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/posts", token).body())
                 .as_array()) {
            const auto& obj = row.as_object();
            if (obj.at("title").as_string() == "Ivy's log") {
                ivy_log = std::string{obj.at("id").as_string()};
                CHECK(obj.at("can_lock").as_bool() == true); // owner sees it too
            }
            if (obj.at("parent_id").is_string()) {
                CHECK(obj.at("can_lock").as_bool() == false); // replies never
                CHECK(obj.at("can_move").as_bool() == false);
            }
        }
        // The same thread from the author's side: she may lock it, but cannot
        // move it — recategorizing belongs to the board's owner.
        for (const auto& row :
             json::parse(
                 send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/posts", ivy).body())
                 .as_array()) {
            const auto& obj = row.as_object();
            if (obj.at("id").as_string() == ivy_log) {
                CHECK(obj.at("can_lock").as_bool() == true);
                CHECK(obj.at("can_move").as_bool() == false);
            }
            if (obj.at("parent_id").is_null() && obj.at("author").as_string() != "ivy") {
                CHECK(obj.at("can_lock").as_bool() == false); // not her thread
            }
        }
        REQUIRE(send(s.port, http::verb::post,
                     "/api/v1/spaces/" + sid + "/posts/" + ivy_log + "/lock", ivy,
                     json::serialize(json::object{{"locked", true}}))
                    .result_int() == 200);
        // The author cannot reply to their own locked thread either.
        CHECK(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/posts", ivy,
                   json::serialize(
                       json::object{{"body", "<p>still mine</p>"}, {"parent_id", ivy_log}}))
                  .result_int() == 403);
        CHECK(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/posts", token,
                   json::serialize(
                       json::object{{"body", "<p>owner reply</p>"}, {"parent_id", ivy_log}}))
                  .result_int() == 403);
        // Author edits survive the lock: the lock freezes discussion, not the
        // authors' words.
        REQUIRE(send(s.port, http::verb::patch, "/api/v1/spaces/" + sid + "/posts/" + ivy_log, ivy,
                     json::serialize(json::object{{"body", "<p>day one, amended</p>"}}))
                    .result_int() == 200);
        // Neither author-nor-owner may lock someone else's thread.
        CHECK(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/posts/" + tid + "/lock",
                   ivy, json::serialize(json::object{{"locked", true}}))
                  .result_int() == 403);
        // The owner's unlock overrides the author's lock; replies return.
        REQUIRE(send(s.port, http::verb::post,
                     "/api/v1/spaces/" + sid + "/posts/" + ivy_log + "/lock", token,
                     json::serialize(json::object{{"locked", false}}))
                    .result_int() == 200);
        REQUIRE(
            send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/posts", ivy,
                 json::serialize(json::object{{"body", "<p>day two</p>"}, {"parent_id", ivy_log}}))
                .result_int() == 201);
        // And a locked thread still deletes: the owner re-locks, then cleans
        // up so the later empty-listing checks hold.
        REQUIRE(send(s.port, http::verb::post,
                     "/api/v1/spaces/" + sid + "/posts/" + ivy_log + "/lock", token,
                     json::serialize(json::object{{"locked", true}}))
                    .result_int() == 200);
        CHECK(
            send(s.port, http::verb::delete_, "/api/v1/spaces/" + sid + "/posts/" + ivy_log, token)
                .result_int() == 204);

        // Authors may delete their own posts; non-authors may not. The space
        // owner can delete anything (thread deletion cascades to replies).
        // ivy did not author the thread and is not the owner/admin.
        CHECK(send(s.port, http::verb::delete_, "/api/v1/spaces/" + sid + "/posts/" + tid, ivy)
                  .result_int() == 404);
        // ivy authored the reply: author delete works.
        CHECK(send(s.port, http::verb::delete_, "/api/v1/spaces/" + sid + "/posts/" + reply_id, ivy)
                  .result_int() == 204);
        CHECK(send(s.port, http::verb::delete_, "/api/v1/spaces/" + sid + "/posts/" + tid, token)
                  .result_int() == 204);
        CHECK(json::parse(
                  send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/posts", token).body())
                  .as_array()
                  .empty());
    }

    SECTION("calendar: events and date polls with voting") {
        const auto created =
            send(s.port, http::verb::post, "/api/v1/spaces", token,
                 json::serialize(json::object{{"name", "Team calendar"}, {"kind", "calendar"}}));
        REQUIRE(created.result_int() == 201);
        const std::string sid =
            std::string{json::parse(created.body()).as_object().at("id").as_string()};

        // Events: create, list, validate bad dates, delete by author.
        const auto ev = send(
            s.port, http::verb::post, "/api/v1/spaces/" + sid + "/calendar/events", token,
            json::serialize(json::object{
                {"title", "Standup"}, {"starts_at", "2026-12-24T09:00:00Z"}, {"all_day", false}}));
        REQUIRE(ev.result_int() == 201);
        const auto ev_obj = json::parse(ev.body()).as_object();
        CHECK(ev_obj.at("starts_at").as_string().find("2026-12-24") == 0);
        CHECK(ev_obj.at("can_delete").as_bool());
        const std::string ev_id = std::string{ev_obj.at("id").as_string()};

        CHECK(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/calendar/events", token,
                   json::serialize(json::object{{"title", "Bad"}, {"starts_at", "not a date"}}))
                  .result_int() == 400);
        CHECK(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/calendar/events", token,
                   json::serialize(json::object{{"title", ""}, {"starts_at", "2026-12-24"}}))
                  .result_int() == 400);

        // Ranges: a same-day time window and a multi-day span both round-trip;
        // an end before the start is refused.
        const auto window =
            send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/calendar/events", token,
                 json::serialize(json::object{{"title", "Workshop"},
                                              {"starts_at", "2026-12-24T09:00:00Z"},
                                              {"ends_at", "2026-12-24T12:00:00Z"}}));
        REQUIRE(window.result_int() == 201);
        CHECK(json::parse(window.body()).as_object().at("ends_at").as_string().find("2026-12-24") !=
              std::string::npos);
        const auto spanning =
            send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/calendar/events", token,
                 json::serialize(json::object{{"title", "Offsite"},
                                              {"starts_at", "2027-01-04T00:00:00Z"},
                                              {"ends_at", "2027-01-06T00:00:00Z"},
                                              {"all_day", true}}));
        REQUIRE(spanning.result_int() == 201);
        CHECK(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/calendar/events", token,
                   json::serialize(json::object{{"title", "Backwards"},
                                                {"starts_at", "2026-12-24T12:00:00Z"},
                                                {"ends_at", "2026-12-24T09:00:00Z"}}))
                  .result_int() == 400);

        const auto listed =
            send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/calendar/events", token);
        REQUIRE(listed.result_int() == 200);
        CHECK(json::parse(listed.body()).as_array().size() == 3);

        // A second user with a viewer grant can see events but not create them.
        REQUIRE(
            send(s.port, http::verb::post, "/api/v1/auth/register", "",
                 json::serialize(json::object{{"username", "pat"}, {"password", "native pass 3"}}))
                .result_int() == 201);
        const std::string pat = login_token(s.port, "pat", "native pass 3");
        REQUIRE(!pat.empty());
        REQUIRE(send(s.port, http::verb::post, "/api/v1/grants", token,
                     json::serialize(json::object{{"space_id", sid},
                                                  {"principal_type", "user"},
                                                  {"principal", "pat"},
                                                  {"role", "viewer"}}))
                    .result_int() == 201);
        CHECK(send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/calendar/events", pat)
                  .result_int() == 200);
        CHECK(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/calendar/events", pat,
                   json::serialize(
                       json::object{{"title", "Nope"}, {"starts_at", "2026-12-25T10:00:00Z"}}))
                  .result_int() == 403);

        // Date polls: create with options, viewers can vote, voting replaces.
        const auto poll =
            send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/calendar/polls", token,
                 json::serialize(json::object{{"question", "Team dinner"},
                                              {"dates", json::array{"2026-12-26", "2026-12-27"}}}));
        REQUIRE(poll.result_int() == 201);
        const auto poll_obj = json::parse(poll.body()).as_object();
        const std::string poll_id = std::string{poll_obj.at("id").as_string()};
        REQUIRE(poll_obj.at("options").as_array().size() == 2);
        const std::string opt_a =
            std::string{poll_obj.at("options").as_array().at(0).as_object().at("id").as_string()};
        const std::string opt_b =
            std::string{poll_obj.at("options").as_array().at(1).as_object().at("id").as_string()};

        // Viewer (not author) votes — the point of polls.
        REQUIRE(send(s.port, http::verb::post,
                     "/api/v1/spaces/" + sid + "/calendar/polls/" + poll_id + "/votes", pat,
                     json::serialize(json::object{{"option_ids", json::array{opt_a}}}))
                    .result_int() == 204);
        // Voting again replaces the previous selection.
        REQUIRE(send(s.port, http::verb::post,
                     "/api/v1/spaces/" + sid + "/calendar/polls/" + poll_id + "/votes", pat,
                     json::serialize(json::object{{"option_ids", json::array{opt_b}}}))
                    .result_int() == 204);
        REQUIRE(send(s.port, http::verb::post,
                     "/api/v1/spaces/" + sid + "/calendar/polls/" + poll_id + "/votes", token,
                     json::serialize(json::object{{"option_ids", json::array{opt_b}}}))
                    .result_int() == 204);

        const auto polls =
            send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/calendar/polls", pat);
        REQUIRE(polls.result_int() == 200);
        const auto fetched = json::parse(polls.body()).as_array().at(0).as_object();
        CHECK(fetched.at("closed").as_bool() == false);
        CHECK(!fetched.at("can_delete").as_bool()); // pat is not the author
        const auto& opts = fetched.at("options").as_array();
        CHECK(opts.at(0).as_object().at("voters").as_array().empty());
        CHECK(opts.at(1).as_object().at("voters").as_array().size() == 2);

        // Closing stops voting; author (or owner) can close and delete.
        REQUIRE(send(s.port, http::verb::patch,
                     "/api/v1/spaces/" + sid + "/calendar/polls/" + poll_id, token,
                     json::serialize(json::object{{"closed", true}}))
                    .result_int() == 200);
        CHECK(send(s.port, http::verb::post,
                   "/api/v1/spaces/" + sid + "/calendar/polls/" + poll_id + "/votes", pat,
                   json::serialize(json::object{{"option_ids", json::array{opt_a}}}))
                  .result_int() == 409);
        CHECK(send(s.port, http::verb::patch,
                   "/api/v1/spaces/" + sid + "/calendar/polls/" + poll_id, pat,
                   json::serialize(json::object{{"closed", false}}))
                  .result_int() == 404); // not author/owner: nothing updated

        CHECK(send(s.port, http::verb::delete_,
                   "/api/v1/spaces/" + sid + "/calendar/events/" + ev_id, pat)
                  .result_int() == 404);
        CHECK(send(s.port, http::verb::delete_,
                   "/api/v1/spaces/" + sid + "/calendar/events/" + ev_id, token)
                  .result_int() == 204);
        CHECK(send(s.port, http::verb::delete_,
                   "/api/v1/spaces/" + sid + "/calendar/polls/" + poll_id, token)
                  .result_int() == 204);
        CHECK(json::parse(
                  send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/calendar/polls", token)
                      .body())
                  .as_array()
                  .empty());
    }

    SECTION("recipes: books, tags, search and scrape validation") {
        const auto created =
            send(s.port, http::verb::post, "/api/v1/spaces", token,
                 json::serialize(json::object{{"name", "Kitchen"}, {"kind", "recipe"}}));
        REQUIRE(created.result_int() == 201);
        const std::string sid =
            std::string{json::parse(created.body()).as_object().at("id").as_string()};

        // Books organize recipes; a recipe can live in several at once.
        const auto book = send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/recipe-books",
                               token, json::serialize(json::object{{"name", "Desserts"}}));
        REQUIRE(book.result_int() == 201);
        const std::string book_id =
            std::string{json::parse(book.body()).as_object().at("id").as_string()};
        const auto book2 = send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/recipe-books",
                                token, json::serialize(json::object{{"name", "Weekends"}}));
        REQUIRE(book2.result_int() == 201);
        const std::string book2_id =
            std::string{json::parse(book2.body()).as_object().at("id").as_string()};

        const auto add = [&](const char* title, const char* tag,
                             const std::vector<std::string>& in_books) {
            json::object payload{{"title", title},
                                 {"ingredients", json::array{"flour", "milk"}},
                                 {"steps", json::array{"mix", "fry"}},
                                 {"tags", json::array{tag}},
                                 {"servings", "4"}};
            if (!in_books.empty()) {
                json::array ids;
                for (const auto& id : in_books) {
                    ids.push_back(json::value{id});
                }
                payload["book_ids"] = std::move(ids);
            }
            return send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/recipes", token,
                        json::serialize(payload));
        };
        REQUIRE(add("Pancakes", "breakfast", {}).result_int() == 201);
        REQUIRE(add("Waffles", "breakfast", {book_id}).result_int() == 201);
        REQUIRE(add(" Chili ", "dinner", {}).result_int() == 201); // title trimmed? stored verbatim
        CHECK(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/recipes", token,
                   json::serialize(json::object{{"title", "No ingredients"},
                                                {"ingredients", json::array{"x"}}}))
                  .result_int() == 201);
        CHECK(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/recipes", token,
                   json::serialize(json::object{{"title", ""}}))
                  .result_int() == 400);
        CHECK(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/recipes", token,
                   json::serialize(json::object{{"title", "Bad tag"},
                                                {"tags", json::array{"Sweet Potatoes!"}}}))
                  .result_int() == 400);
        CHECK(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/recipes", token,
                   json::serialize(json::object{
                       {"title", "Foreign book"},
                       {"book_ids", json::array{"00000000-0000-4000-8000-000000000000"}}}))
                  .result_int() == 400);

        // Single-recipe fetch reflects the multi-book membership.
        const std::string waffles_id =
            std::string{json::parse(send(s.port, http::verb::get,
                                         "/api/v1/spaces/" + sid + "/recipes?q=waffle", token)
                                        .body())
                            .as_array()
                            .at(0)
                            .as_object()
                            .at("id")
                            .as_string()};
        const auto edited =
            send(s.port, http::verb::put, "/api/v1/spaces/" + sid + "/recipes/" + waffles_id, token,
                 json::serialize(json::object{
                     {"title", "Belgian waffles"},
                     {"ingredients", json::array{"flour", "eggs"}},
                     {"steps", json::array{"mix", "bake"}},
                     {"tags", json::array{"brunch"}},
                     {"book_ids", json::array{book_id, book2_id}},
                     {"servings", "2"},
                     {"prep_minutes", 5},
                     {"image_urls", json::array{"https://cdn.example.com/a.jpg",
                                                "https://cdn.example.com/b.jpg"}},
                     {"nutrition",
                      json::array{json::object{{"label", "calories"}, {"value", "290 kcal"}},
                                  json::object{{"label", "protein"}, {"value", "7 g"}}}}}));
        REQUIRE(edited.result_int() == 200);
        const auto single = send(s.port, http::verb::get,
                                 "/api/v1/spaces/" + sid + "/recipes/" + waffles_id, token);
        REQUIRE(single.result_int() == 200);
        {
            const auto obj = json::parse(single.body()).as_object();
            CHECK(obj.at("title").as_string() == "Belgian waffles");
            CHECK(obj.at("can_edit").as_bool() == true);
            REQUIRE(obj.at("book_ids").as_array().size() == 2);
            CHECK(obj.at("book_ids").as_array().at(0).as_string() == book_id);
            CHECK(obj.at("book_ids").as_array().at(1).as_string() == book2_id);
            CHECK(obj.at("prep_minutes").as_int64() == 5);
            REQUIRE(obj.at("image_urls").as_array().size() == 2);
            CHECK(obj.at("image_urls").as_array().at(0).as_string() ==
                  "https://cdn.example.com/a.jpg");
            const auto& nutrition = obj.at("nutrition").as_array();
            REQUIRE(nutrition.size() == 2);
            CHECK(nutrition.at(0).as_object().at("label").as_string() == "calories");
            CHECK(nutrition.at(1).as_object().at("value").as_string() == "7 g");
        }
        CHECK(send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/recipes?q=waffle", token)
                  .result_int() == 200); // old title no longer matches
        CHECK(json::parse(send(s.port, http::verb::get,
                               "/api/v1/spaces/" + sid + "/recipes?q=belgian", token)
                              .body())
                  .as_array()
                  .size() == 1);
        CHECK(send(s.port, http::verb::put, "/api/v1/spaces/" + sid + "/recipes/" + waffles_id,
                   token, json::serialize(json::object{{"title", ""}}))
                  .result_int() == 400);

        // Search and tag/book filters compose; a recipe in two books shows in both.
        const auto by_q =
            send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/recipes?q=pancake", token);
        REQUIRE(by_q.result_int() == 200);
        CHECK(json::parse(by_q.body()).as_array().size() == 1);
        const auto by_tag = send(s.port, http::verb::get,
                                 "/api/v1/spaces/" + sid + "/recipes?tag=breakfast", token);
        CHECK(json::parse(by_tag.body()).as_array().size() == 1);
        const auto by_book = send(s.port, http::verb::get,
                                  "/api/v1/spaces/" + sid + "/recipes?book=" + book_id, token);
        CHECK(json::parse(by_book.body()).as_array().size() == 1);
        const auto by_book2 = send(s.port, http::verb::get,
                                   "/api/v1/spaces/" + sid + "/recipes?book=" + book2_id, token);
        CHECK(json::parse(by_book2.body()).as_array().size() == 1);
        const auto unfiled =
            send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/recipes?book=none", token);
        CHECK(json::parse(unfiled.body()).as_array().size() == 3);

        // Scrape rejects non-http URLs up front (no network in tests).
        CHECK(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/recipes/scrape", token,
                   json::serialize(json::object{{"url", "file:///etc/passwd"}}))
                  .result_int() == 422);

        // Deleting one book keeps the recipe filed in the other.
        CHECK(send(s.port, http::verb::delete_,
                   "/api/v1/spaces/" + sid + "/recipe-books/" + book_id, token)
                  .result_int() == 204);
        const auto after_book = send(s.port, http::verb::get,
                                     "/api/v1/spaces/" + sid + "/recipes/" + waffles_id, token);
        REQUIRE(after_book.result_int() == 200);
        {
            const auto books = json::parse(after_book.body()).as_object().at("book_ids");
            REQUIRE(books.as_array().size() == 1);
            CHECK(books.as_array().at(0).as_string() == book2_id);
        }
        const auto book_counts = json::parse(
            send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/recipe-books", token).body());
        for (const auto& entry : book_counts.as_array()) {
            if (entry.as_object().at("id").as_string() == book2_id) {
                CHECK(entry.as_object().at("recipes").as_int64() == 1);
            }
        }

        // Uploaded pictures round-trip, and are dropped on replace/delete.
        const std::string png = std::string("\x89", 1) + "PNG\r\n\x1a\nfake-bytes";
        const auto up =
            send_raw(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/recipe-images", token,
                     png, "image/png");
        REQUIRE(up.result_int() == 201);
        const auto up_obj = json::parse(up.body()).as_object();
        const std::string img_url = std::string{up_obj.at("url").as_string()};
        CHECK(img_url.starts_with("/api/v1/spaces/" + sid + "/recipe-images/"));
        CHECK(send_raw(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/recipe-images", token,
                       png, "image/bmp")
                  .result_int() == 400);
        CHECK(send_raw(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/recipe-images", token,
                       "", "image/png")
                  .result_int() == 400);
        // The url carries no token: the browser appends one for <img> tags.
        const auto served = send(s.port, http::verb::get, img_url + "?token=" + token);
        REQUIRE(served.result_int() == 200);
        CHECK(served.body() == png);
        CHECK(std::string{served.at(http::field::content_type)} == "image/png");
        CHECK(send(s.port, http::verb::get, img_url).result_int() == 401);

        // Recipes accept internal urls as their slideshow; first is the thumbnail.
        const auto pictured = send(
            s.port, http::verb::post, "/api/v1/spaces/" + sid + "/recipes", token,
            json::serialize(json::object{{"title", "Pie"}, {"image_urls", json::array{img_url}}}));
        REQUIRE(pictured.result_int() == 201);
        CHECK(json::parse(pictured.body()).as_object().at("image_urls").as_array().size() == 1);
        const std::string pie_id =
            std::string{json::parse(pictured.body()).as_object().at("id").as_string()};
        CHECK(
            send(s.port, http::verb::put, "/api/v1/spaces/" + sid + "/recipes/" + pie_id, token,
                 json::serialize(json::object{
                     {"title", "Pie"}, {"image_urls", json::array{"https://example.com/pie.jpg"}}}))
                .result_int() == 200);
        // The replaced upload is gone.
        CHECK(send(s.port, http::verb::get, img_url + "?token=" + token).result_int() == 404);
        // Deleting the recipe drops every picture it still references.
        const auto up2 =
            send_raw(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/recipe-images", token,
                     png + "2", "image/png");
        REQUIRE(up2.result_int() == 201);
        const std::string img2_url =
            std::string{json::parse(up2.body()).as_object().at("url").as_string()};
        const auto up3 =
            send_raw(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/recipe-images", token,
                     png + "3", "image/png");
        REQUIRE(up3.result_int() == 201);
        const std::string img3_url =
            std::string{json::parse(up3.body()).as_object().at("url").as_string()};
        REQUIRE(send(s.port, http::verb::put, "/api/v1/spaces/" + sid + "/recipes/" + pie_id, token,
                     json::serialize(json::object{{"title", "Pie"},
                                                  {"image_urls", json::array{img2_url, img3_url}}}))
                    .result_int() == 200);
        REQUIRE(
            send(s.port, http::verb::delete_, "/api/v1/spaces/" + sid + "/recipes/" + pie_id, token)
                .result_int() == 204);
        CHECK(send(s.port, http::verb::get, img2_url + "?token=" + token).result_int() == 404);
        CHECK(send(s.port, http::verb::get, img3_url + "?token=" + token).result_int() == 404);

        // Author can delete their recipe.
        const std::string first_id = std::string{
            json::parse(
                send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/recipes", token).body())
                .as_array()
                .at(0)
                .as_object()
                .at("id")
                .as_string()};
        CHECK(send(s.port, http::verb::delete_, "/api/v1/spaces/" + sid + "/recipes/" + first_id,
                   token)
                  .result_int() == 204);
    }

    SECTION("recipes: pictures serve cached thumbnails") {
        const auto created =
            send(s.port, http::verb::post, "/api/v1/spaces", token,
                 json::serialize(json::object{{"name", "Kitchen"}, {"kind", "recipe"}}));
        REQUIRE(created.result_int() == 201);
        const std::string sid =
            std::string{json::parse(created.body()).as_object().at("id").as_string()};

        // A real decodable photo: the card grid must not pull the original.
        const auto jpeg = image_fixture::rect_jpeg(800, 600);
        const std::string photo{reinterpret_cast<const char*>(jpeg.data()), jpeg.size()};
        const auto up =
            send_raw(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/recipe-images", token,
                     photo, "image/jpeg");
        REQUIRE(up.result_int() == 201);
        const std::string img_url =
            std::string{json::parse(up.body()).as_object().at("url").as_string()};

        const auto thumb =
            send(s.port, http::verb::get, img_url + "/thumb?size=256&token=" + token);
        REQUIRE(thumb.result_int() == 200);
        CHECK(std::string{thumb.at(http::field::content_type)} == "image/jpeg");
        CHECK(thumb.body().size() < photo.size());                   // actually a downsize
        CHECK(thumb.body().starts_with(std::string("\xff\xd8", 2))); // jpeg magic
        // The re-encode is cached: a second request does not add a row.
        auto thumbs =
            ether::test::run(pool.query("SELECT count(*) FROM recipe_thumbnails WHERE size = 256"));
        REQUIRE(std::stoi(*thumbs.rows[0].cells[0]) == 1);
        const auto again =
            send(s.port, http::verb::get, img_url + "/thumb?size=256&token=" + token);
        REQUIRE(again.result_int() == 200);
        CHECK(again.body() == thumb.body());
        thumbs =
            ether::test::run(pool.query("SELECT count(*) FROM recipe_thumbnails WHERE size = 256"));
        CHECK(std::stoi(*thumbs.rows[0].cells[0]) == 1);

        // The slideshow size is a separate cached re-encode; unknown sizes
        // clamp onto 256 rather than growing the cache.
        CHECK(send(s.port, http::verb::get, img_url + "/thumb?size=1024&token=" + token)
                  .result_int() == 200);
        CHECK(send(s.port, http::verb::get, img_url + "/thumb?size=512&token=" + token).body() ==
              thumb.body());
        thumbs = ether::test::run(pool.query("SELECT count(*) FROM recipe_thumbnails"));
        CHECK(std::stoi(*thumbs.rows[0].cells[0]) == 2);

        // Undecodable bytes (the fake png passes upload's mime check) refuse
        // with a clean 404 instead of a broken <img>.
        const auto fake =
            send_raw(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/recipe-images", token,
                     std::string("\x89", 1) + "PNG\r\n\x1a\nfake", "image/png");
        REQUIRE(fake.result_int() == 201);
        const std::string fake_url =
            std::string{json::parse(fake.body()).as_object().at("url").as_string()};
        CHECK(send(s.port, http::verb::get, fake_url + "/thumb?size=256&token=" + token)
                  .result_int() == 404);
        // Media auth: no token, no thumbnail.
        CHECK(send(s.port, http::verb::get, img_url + "/thumb?size=256").result_int() == 401);
    }

    SECTION("recipes: tag canonicalization and management") {
        const auto created =
            send(s.port, http::verb::post, "/api/v1/spaces", token,
                 json::serialize(json::object{{"name", "Bakery"}, {"kind", "recipe"}}));
        REQUIRE(created.result_int() == 201);
        const std::string sid =
            std::string{json::parse(created.body()).as_object().at("id").as_string()};

        const auto add = [&](const char* title, const json::array& tags) {
            return send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/recipes", token,
                        json::serialize(json::object{{"title", title}, {"tags", tags}}));
        };

        // Variants unify on write: case, edge junk and inner double spaces.
        REQUIRE(add("Cake", json::array{" Cake ", "cake"}).result_int() == 201);
        REQUIRE(add("Pie", json::array{"Sweet  Pie", "--pie--"}).result_int() == 201);
        const auto listing =
            send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/recipes", token);
        const auto recipes = json::parse(listing.body()).as_array();
        REQUIRE(recipes.size() == 2);
        const auto tags_of = [&recipes](const char* title) {
            for (const auto& entry : recipes) {
                if (entry.as_object().at("title").as_string() == title) {
                    return entry.as_object().at("tags").as_array();
                }
            }
            return json::array{};
        };
        const auto cake_tags = tags_of("Cake");
        REQUIRE(cake_tags.size() == 1);
        CHECK(cake_tags.at(0).as_string() == "cake");
        const auto pie_tags = tags_of("Pie");
        REQUIRE(pie_tags.size() == 2);
        CHECK(pie_tags.at(0).as_string() == "sweet pie");
        CHECK(pie_tags.at(1).as_string() == "pie");

        // Usage listing aggregates per tag.
        const auto tags =
            send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/recipe-tags", token);
        REQUIRE(tags.result_int() == 200);
        const auto usage = json::parse(tags.body()).as_array();
        REQUIRE(usage.size() == 3);
        CHECK(usage.at(0).as_object().at("tag").as_string() == "cake");
        CHECK(usage.at(0).as_object().at("recipes").as_int64() == 1);

        // Renaming onto an existing tag merges: "pie" folds into "cake".
        const auto merged =
            send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/recipe-tags/rename", token,
                 json::serialize(json::object{{"from", "pie"}, {"to", "cake"}}));
        REQUIRE(merged.result_int() == 200);
        CHECK(json::parse(merged.body()).as_object().at("renamed").as_int64() == 1);
        const auto after =
            send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/recipes?tag=cake", token);
        CHECK(json::parse(after.body()).as_array().size() == 2);

        // Renames canonicalize their target; garbage stays rejected.
        const auto sloppy =
            send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/recipe-tags/rename", token,
                 json::serialize(json::object{{"from", "sweet pie"}, {"to", " Sweet  Pie "}}));
        REQUIRE(sloppy.result_int() == 200);
        CHECK(json::parse(
                  send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/recipe-tags", token)
                      .body())
                  .as_array()
                  .size() == 2);
        CHECK(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/recipe-tags/rename", token,
                   json::serialize(json::object{{"from", "cake"}, {"to", "Not Valid!"}}))
                  .result_int() == 400);

        // Deleting strips the tag everywhere and reports the count.
        const auto removed =
            send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/recipe-tags/delete", token,
                 json::serialize(json::object{{"tag", "sweet pie"}}));
        REQUIRE(removed.result_int() == 200);
        CHECK(json::parse(removed.body()).as_object().at("deleted").as_int64() == 1);
        CHECK(json::parse(
                  send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/recipe-tags", token)
                      .body())
                  .as_array()
                  .size() == 1);
    }

    SECTION("recipes: export and import bundles") {
        const auto created =
            send(s.port, http::verb::post, "/api/v1/spaces", token,
                 json::serialize(json::object{{"name", "Bundle Kitchen"}, {"kind", "recipe"}}));
        REQUIRE(created.result_int() == 201);
        const std::string sid =
            std::string{json::parse(created.body()).as_object().at("id").as_string()};
        const auto book = send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/recipe-books",
                               token, json::serialize(json::object{{"name", "Desserts"}}));
        REQUIRE(book.result_int() == 201);
        const std::string book_id =
            std::string{json::parse(book.body()).as_object().at("id").as_string()};
        const std::string png = std::string("\x89PNG\r\n\x1a\n", 8) + "fake-image-payload";
        const std::string webp = std::string("RIFF0000WEBP", 12);
        const auto image =
            send_raw(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/recipe-images", token,
                     png, "image/png");
        REQUIRE(image.result_int() == 201);
        REQUIRE(image.result_int() == 201);
        const std::string image_id =
            std::string{json::parse(image.body()).as_object().at("id").as_string()};

        const auto seed = [&](const std::string& /*title*/, const std::string& body) {
            const auto res =
                send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/recipes", token, body);
            REQUIRE(res.result_int() == 201);
            return std::string{json::parse(res.body()).as_object().at("id").as_string()};
        };
        seed("Pancakes", json::serialize(json::object{{"title", "Pancakes"},
                                                      {"ingredients", json::array{"flour"}},
                                                      {"steps", json::array{"mix"}},
                                                      {"tags", json::array{"breakfast"}},
                                                      {"prep_minutes", 10}}));
        const std::string waffles_id = seed(
            "Waffles", json::serialize(json::object{{"title", "Waffles"},
                                                    {"ingredients", json::array{"batter"}},
                                                    {"steps", json::array{"grill"}},
                                                    {"servings", "4"},
                                                    {"cook_minutes", 20},
                                                    {"source_url", "https://example.com/waffles"},
                                                    {"book_ids", json::array{book_id}}}));
        REQUIRE(send(s.port, http::verb::put, "/api/v1/spaces/" + sid + "/recipes/" + waffles_id,
                     token,
                     json::serialize(json::object{
                         {"title", "Waffles"},
                         {"ingredients", json::array{"batter"}},
                         {"steps", json::array{"grill"}},
                         {"servings", "4"},
                         {"cook_minutes", 20},
                         {"source_url", "https://example.com/waffles"},
                         {"book_ids", json::array{book_id}},
                         {"image_urls",
                          json::array{"/api/v1/spaces/" + sid + "/recipe-images/" + image_id}}}))
                    .result_int() == 200);

        const auto export_res =
            send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/recipes/export", token);
        REQUIRE(export_res.result_int() == 200);
        CHECK(export_res[http::field::content_type] == "application/zip");
        std::vector<std::byte> exported;
        exported.reserve(export_res.body().size());
        for (const char c : export_res.body()) {
            exported.push_back(static_cast<std::byte>(c));
        }
        auto fetch = [&exported](std::uint64_t offset,
                                 std::uint32_t length) -> net::awaitable<std::vector<std::byte>> {
            const std::size_t start = static_cast<std::size_t>(offset);
            const std::size_t end =
                std::min(start + static_cast<std::size_t>(length), exported.size());
            co_return std::vector<std::byte>(exported.begin() + static_cast<std::ptrdiff_t>(start),
                                             exported.begin() + static_cast<std::ptrdiff_t>(end));
        };
        auto parsed = ether::test::run(zip::reader::parse(std::move(fetch), exported.size()));
        REQUIRE(parsed.has_value());
        const zip::entry* manifest_entry = nullptr;
        bool saw_manifest = false;
        bool saw_pancakes = false;
        for (const auto& e : parsed->entries()) {
            if (e.name == "manifest.json") {
                saw_manifest = true;
                manifest_entry = &e;
            }
            if (e.name.find("pancakes") != std::string::npos) {
                saw_pancakes = true;
            }
        }
        CHECK(saw_manifest);
        CHECK(saw_pancakes);
        const auto manifest_bytes = ether::test::run(parsed->entry_data(*manifest_entry));
        REQUIRE(manifest_bytes.has_value());
        const auto manifest =
            json::parse(std::string{reinterpret_cast<const char*>(manifest_bytes->data()),
                                    manifest_bytes->size()})
                .as_object();
        CHECK(manifest.at("format").as_string() == "ether-recipes");
        CHECK(manifest.at("count").as_int64() == 2);
        CHECK(manifest.at("books").as_array().at(0).as_object().at("name").as_string() ==
              "Desserts");
        for (const auto& e : parsed->entries()) {
            if (e.name.find("waffles") != std::string::npos && e.name.ends_with(".json")) {
                const auto wj_bytes = ether::test::run(parsed->entry_data(e));
                REQUIRE(wj_bytes.has_value());
                const auto wj = json::parse(
                    std::string{reinterpret_cast<const char*>(wj_bytes->data()), wj_bytes->size()});
                CHECK(wj.as_object().at("cookTime").as_string() == "PT20M");
                CHECK(wj.as_object().at("recipeYield").as_string() == "4");
            }
        }

        // Round-trip into a fresh space: books, images and fields ride along.
        const auto created2 =
            send(s.port, http::verb::post, "/api/v1/spaces", token,
                 json::serialize(json::object{{"name", "Bundle Kitchen 2"}, {"kind", "recipe"}}));
        REQUIRE(created2.result_int() == 201);
        const std::string sid2 =
            std::string{json::parse(created2.body()).as_object().at("id").as_string()};
        const auto imported =
            send(s.port, http::verb::post, "/api/v1/spaces/" + sid2 + "/recipes/import", token,
                 export_res.body());
        REQUIRE(imported.result_int() == 200);
        const auto report = json::parse(imported.body()).as_object();
        CHECK(report.at("format").as_string() == "ether");
        CHECK(report.at("imported").as_int64() == 2);
        CHECK(report.at("images").as_int64() == 1);
        const auto round_tripped =
            json::parse(
                send(s.port, http::verb::get, "/api/v1/spaces/" + sid2 + "/recipes", token).body())
                .as_array();
        REQUIRE(round_tripped.size() == 2);
        bool waffles_ok = false;
        for (const auto& r : round_tripped) {
            const auto& obj = r.as_object();
            if (obj.at("title").as_string() != "Waffles") {
                continue;
            }
            const auto& minutes = obj.at("cook_minutes");
            CHECK(minutes.is_int64());
            if (minutes.is_int64()) {
                CHECK(minutes.get_int64() == 20);
            }
            CHECK(obj.at("image_urls").as_array().size() == 1);
            waffles_ok = minutes.is_int64() && minutes.get_int64() == 20;
        }
        CHECK(waffles_ok);
        const auto books2 = json::parse(send(s.port, http::verb::get,
                                             "/api/v1/spaces/" + sid2 + "/recipe-books", token)
                                            .body())
                                .as_array();
        REQUIRE(books2.size() == 1);
        CHECK(books2.at(0).as_object().at("recipes").as_int64() == 1);
        // Re-importing skips every title instead of duplicating.
        const auto again =
            send(s.port, http::verb::post, "/api/v1/spaces/" + sid2 + "/recipes/import", token,
                 export_res.body());
        REQUIRE(again.result_int() == 200);
        CHECK(json::parse(again.body()).as_object().at("imported").as_int64() == 0);
        CHECK(json::parse(again.body()).as_object().at("skipped").as_array().size() == 2);

        // Recipya: <title>/recipe.json + sibling image; the sealed-away image
        // URL pointing at the old server is ignored in favour of the file.
        // Mirrors the real recipya export quirks: accented + Title Case
        // tags, an attribution instead of a URL, servingSize in nutrition.
        const std::string challah_recipe = R"json({
            "@type": "Recipe", "name": "Challah", "cookTime": "PT45M",
            "keywords": "Crème Brûlée, Challah", "recipeCategory": "Side Dish",
            "recipeCuisine": "French",
            "recipeYield": 24, "url": "Janine's Teacher",
            "nutrition": {"calories": "124", "carbohydrateContent": "22",
                          "servingSize": "24"},
            "image": "http://0.0.0.0:8085/data/images/x.webp",
            "recipeIngredient": ["flour"], "recipeInstructions": [{"text": "braid"}]})json";
        const auto challah_zip =
            make_zip({{"Challah/recipe.json", challah_recipe}, {"Challah/img.webp", webp}});
        const auto challah_res =
            send(s.port, http::verb::post, "/api/v1/spaces/" + sid2 + "/recipes/import", token,
                 challah_zip);
        REQUIRE(challah_res.result_int() == 200);
        CHECK(json::parse(challah_res.body()).as_object().at("format").as_string() == "recipya");
        CHECK(json::parse(challah_res.body()).as_object().at("images").as_int64() == 1);
        const auto after_challah =
            json::parse(
                send(s.port, http::verb::get, "/api/v1/spaces/" + sid2 + "/recipes", token).body())
                .as_array();
        for (const auto& r : after_challah) {
            if (r.as_object().at("title").as_string() == "Challah") {
                CHECK(r.as_object().at("cook_minutes").as_int64() == 45);
                CHECK(std::string_view{
                    r.as_object().at("image_urls").as_array().at(0).as_string().c_str()}
                          .starts_with("/api/v1/spaces"));
                bool carbs = false;
                for (const auto& n : r.as_object().at("nutrition").as_array()) {
                    if (n.as_object().at("label").as_string() == "carbohydrates") {
                        carbs = true;
                    }
                }
                CHECK(carbs);
            }
        }

        // Mealie: slug json + images/<slug>/; display strings for ingredients.
        const std::string mealie_recipe = R"json({
            "name": "Protein Pancakes", "recipeYield": "4 servings",
            "recipeIngredient": [{"display": "2 cups oats"}],
            "recipeInstructions": [{"text": "blend"}],
            "orgURL": "https://example.com/pp", "tags": [{"name": "high-protein"}],
            "nutrition": {"calories": "400"}})json";
        const auto mealie_zip = make_zip({{"pancakes-mealie.json", mealie_recipe},
                                          {"images/pancakes-mealie/original.webp", webp}});
        REQUIRE(send(s.port, http::verb::post, "/api/v1/spaces/" + sid2 + "/recipes/import", token,
                     mealie_zip)
                    .result_int() == 200);
        const auto after_mealie =
            json::parse(
                send(s.port, http::verb::get, "/api/v1/spaces/" + sid2 + "/recipes", token).body())
                .as_array();
        for (const auto& r : after_mealie) {
            if (r.as_object().at("title").as_string() == "Protein Pancakes") {
                CHECK(r.as_object().at("source_url").as_string() == "https://example.com/pp");
                CHECK(r.as_object().at("ingredients").as_array().at(0).as_string() ==
                      "2 cups oats");
            }
        }

        // Tandoor: YAML exports with nested ingredient maps.
        const std::string tandoor_yaml = "name: Baked Cheesecake\n"
                                         "servings: 12\n"
                                         "working_time: 20\n"
                                         "waiting_time: 60\n"
                                         "source_url: https://example.com/cheesecake\n"
                                         "ingredients:\n"
                                         "  - 200 g flour\n"
                                         "  - amount: 3\n"
                                         "    unit: eggs\n"
                                         "steps:\n"
                                         "  - instruction: bake it\n"
                                         "tags:\n"
                                         "  - Dessert\n"
                                         "nutrition:\n"
                                         "  calories: 300\n"
                                         "image: cheesecake-img.webp\n";
        const auto tandoor_zip =
            make_zip({{"cheesecake.yaml", tandoor_yaml}, {"cheesecake-img.webp", webp}});
        const auto tandoor_res =
            send(s.port, http::verb::post, "/api/v1/spaces/" + sid2 + "/recipes/import", token,
                 tandoor_zip);
        REQUIRE(tandoor_res.result_int() == 200);
        CHECK(json::parse(tandoor_res.body()).as_object().at("format").as_string() == "tandoor");
        const auto after_tandoor =
            json::parse(
                send(s.port, http::verb::get, "/api/v1/spaces/" + sid2 + "/recipes", token).body())
                .as_array();
        for (const auto& r : after_tandoor) {
            if (r.as_object().at("title").as_string() == "Baked Cheesecake") {
                CHECK(r.as_object().at("prep_minutes").as_int64() == 20);
                CHECK(r.as_object().at("cook_minutes").as_int64() == 60);
                CHECK(r.as_object().at("ingredients").as_array().at(1).as_string() == "3 eggs");
                CHECK(r.as_object().at("image_urls").as_array().size() == 1);
            }
        }

        // A zip with no recognizable recipe payload is refused, not guessed.
        const auto junk = make_zip({{"hello.txt", "nothing here"}});
        CHECK(send(s.port, http::verb::post, "/api/v1/spaces/" + sid2 + "/recipes/import", token,
                   junk)
                  .result_int() == 400);
    }

    SECTION("recipes: url escaping, image id guards, corrupt bundle members") {
        const auto created =
            send(s.port, http::verb::post, "/api/v1/spaces", token,
                 json::serialize(json::object{{"name", "Edge Kitchen"}, {"kind", "recipe"}}));
        REQUIRE(created.result_int() == 201);
        const std::string sid =
            std::string{json::parse(created.body()).as_object().at("id").as_string()};
        const auto seed = [&](const std::string& body) {
            const auto res =
                send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/recipes", token, body);
            REQUIRE(res.result_int() == 201);
            return std::string{json::parse(res.body()).as_object().at("id").as_string()};
        };

        // External image links are arbitrary http URLs: commas, quotes and
        // backslashes must survive the text[] literal round-trip intact.
        const std::string spiky = R"(https://imgs.example.com/a,b.jpg?q="x"&r=\y)";
        const std::string spiky_id =
            seed(json::serialize(json::object{{"title", "Spiky Links"},
                                              {"ingredients", json::array{"flour"}},
                                              {"steps", json::array{"mix"}},
                                              {"image_urls", json::array{spiky}}}));
        auto body = json::parse(
            send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/recipes/" + spiky_id, token)
                .body());
        CHECK(body.as_object().at("image_urls").as_array().size() == 1);
        CHECK(body.as_object().at("image_urls").as_array().at(0).as_string() == spiky);

        // A crafted image path with a non-uuid 36-char suffix stores, updates
        // away and deletes without tripping the uuid cast into a 500.
        const std::string bogus =
            "/api/v1/spaces/" + sid + "/recipe-images/gggg0000-uuuu-iiii-dddd-000000000000";
        const std::string crafted_id =
            seed(json::serialize(json::object{{"title", "Crafted Link"},
                                              {"ingredients", json::array{"flour"}},
                                              {"steps", json::array{"mix"}},
                                              {"image_urls", json::array{bogus}}}));
        CHECK(send(s.port, http::verb::put, "/api/v1/spaces/" + sid + "/recipes/" + crafted_id,
                   token,
                   json::serialize(json::object{{"title", "Crafted Link"},
                                                {"ingredients", json::array{"flour"}},
                                                {"steps", json::array{"mix"}}}))
                  .result_int() == 200);
        CHECK(send(s.port, http::verb::delete_, "/api/v1/spaces/" + sid + "/recipes/" + spiky_id,
                   token)
                  .result_int() == 204);
        CHECK(send(s.port, http::verb::delete_, "/api/v1/spaces/" + sid + "/recipes/" + crafted_id,
                   token)
                  .result_int() == 204);

        // One corrupt member file fails alone; the rest of the bundle imports.
        const std::string good_recipe = R"json({
            "name": "Still Good", "recipeIngredient": ["flour"],
            "recipeInstructions": [{"text": "bake"}]})json";
        const auto ether_zip =
            make_zip({{"manifest.json", R"({"format": "ether-recipes", "version": 1})"},
                      {"recipes/still-good.json", good_recipe},
                      {"recipes/broken.json", "not json {{{"}});
        const auto ether_res = send(s.port, http::verb::post,
                                    "/api/v1/spaces/" + sid + "/recipes/import", token, ether_zip);
        REQUIRE(ether_res.result_int() == 200);
        const auto ether_report = json::parse(ether_res.body()).as_object();
        CHECK(ether_report.at("format").as_string() == "ether");
        CHECK(ether_report.at("imported").as_int64() == 1);
        REQUIRE(ether_report.at("failed").as_array().size() == 1);
        CHECK(ether_report.at("failed").as_array().at(0).as_object().at("title").as_string() ==
              "recipes/broken.json");

        // Same isolation for a corrupt recipya member.
        const auto recipya_zip =
            make_zip({{"Fine Soup/recipe.json", R"json({"name": "Fine Soup"})json"},
                      {"Broken Stew/recipe.json", "{"}});
        const auto recipya_res =
            send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/recipes/import", token,
                 recipya_zip);
        REQUIRE(recipya_res.result_int() == 200);
        const auto recipya_report = json::parse(recipya_res.body()).as_object();
        CHECK(recipya_report.at("imported").as_int64() == 1);
        REQUIRE(recipya_report.at("failed").as_array().size() == 1);
        CHECK(recipya_report.at("failed").as_array().at(0).as_object().at("title").as_string() ==
              "Broken Stew/recipe.json");

        // Third-party exports arrive deflate-compressed (method 8): the
        // reader must inflate members it did not write itself.
        const std::string webp_magic = std::string("RIFF0000WEBP", 12);
        const auto deflated_zip =
            make_zip_mixed({{"Deflated Soup/soup.webp", webp_magic}},
                           {{"Deflated Soup/recipe.json",
                             R"json({"name": "Deflated Soup", "recipeIngredient": ["leek"],
                                     "recipeInstructions": [{"text": "simmer"}]})json"}});
        const auto deflated_res =
            send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/recipes/import", token,
                 deflated_zip);
        REQUIRE(deflated_res.result_int() == 200);
        const auto deflated_report = json::parse(deflated_res.body()).as_object();
        CHECK(deflated_report.at("format").as_string() == "recipya");
        CHECK(deflated_report.at("imported").as_int64() == 1);
        CHECK(deflated_report.at("images").as_int64() == 1);
    }

    SECTION("messages, notifications and blocks") {
        REQUIRE(
            send(s.port, http::verb::post, "/api/v1/auth/register", "",
                 json::serialize(json::object{{"username", "msg-a"}, {"password", "msg pass 1"}}))
                .result_int() == 201);
        REQUIRE(
            send(s.port, http::verb::post, "/api/v1/auth/register", "",
                 json::serialize(json::object{{"username", "msg-b"}, {"password", "msg pass 2"}}))
                .result_int() == 201);
        const std::string alice = login_token(s.port, "msg-a", "msg pass 1");
        const std::string bob = login_token(s.port, "msg-b", "msg pass 2");
        REQUIRE(!alice.empty());
        REQUIRE(!bob.empty());
        const std::string alice_id =
            std::string{json::parse(send(s.port, http::verb::get, "/api/v1/me", alice).body())
                            .as_object()
                            .at("id")
                            .as_string()};
        const std::string bob_id =
            std::string{json::parse(send(s.port, http::verb::get, "/api/v1/me", bob).body())
                            .as_object()
                            .at("id")
                            .as_string()};

        // No chat key, no conversation: both sides register one (opaque blobs
        // here — the crypto is pinned in the client crypto tests).
        REQUIRE(send(s.port, http::verb::put, "/api/v1/chat/identity", alice,
                     json::serialize(json::object{
                         {"public_key", json::string(kSpkiA)}, {"blob", "YQ=="}, {"iv", "aTE="}}))
                    .result_int() == 200);
        REQUIRE(send(s.port, http::verb::put, "/api/v1/chat/identity", bob,
                     json::serialize(json::object{
                         {"public_key", json::string(kSpkiB)}, {"blob", "Yg=="}, {"iv", "aTI="}}))
                    .result_int() == 200);

        // DM created, then reused on the second attempt.
        const auto convo = send(s.port, http::verb::post, "/api/v1/messages", alice,
                                json::serialize(json::object{{"member_ids", json::array{bob_id}}}));
        REQUIRE(convo.result_int() == 201);
        const std::string cid =
            std::string{json::parse(convo.body()).as_object().at("id").as_string()};
        CHECK(send(s.port, http::verb::post, "/api/v1/messages", alice,
                   json::serialize(json::object{{"member_ids", json::array{bob_id}}}))
                  .result_int() == 200);

        // A send needs a current era: real clients seed era 0 right after the
        // create, and a bagless conversation refuses messages (they would be
        // sealed-on-arrival under a vacuous era 0).
        CHECK(send(s.port, http::verb::post, "/api/v1/messages/" + cid, alice,
                   json::serialize(json::object{{"body", "aGV5IHRoZXJl"}, {"iv", "aXZ2"}}))
                  .result_int() == 400);
        REQUIRE(
            send(s.port, http::verb::put, "/api/v1/conversations/" + cid + "/keys", alice,
                 json::serialize(json::object{
                     {"bags",
                      json::array{
                          json::object{{"user_id", alice_id}, {"blob", "QQ=="}, {"iv", "MQ=="}},
                          json::object{{"user_id", bob_id}, {"blob", "Qg=="}, {"iv", "Mg=="}}}}}))
                .result_int() == 200);

        // Messages flow both ways as opaque blobs; the recipient sees an
        // unread count and never any plaintext in the summary.
        REQUIRE(send(s.port, http::verb::post, "/api/v1/messages/" + cid, alice,
                     json::serialize(json::object{{"body", "aGV5IHRoZXJl"}, {"iv", "aXZ2"}}))
                    .result_int() == 201);
        const auto bob_convos =
            json::parse(send(s.port, http::verb::get, "/api/v1/messages", bob).body()).as_array();
        REQUIRE(bob_convos.size() == 1);
        CHECK(bob_convos.at(0).as_object().at("unread").as_int64() == 1);
        // The list carries no body preview at all — bodies are ciphertext.
        CHECK(!bob_convos.at(0).as_object().contains("last_body"));

        // Presence rides session activity: alice just acted, so she is online
        // to bob; past the away window the dot clears to 'away', then offline.
        // An explicit app report (POST /api/v1/presence) wins over the ladder
        // while fresh — even against fresh sync traffic.
        {
            const auto member_of = [&](const json::value& convos,
                                       const std::string& needle) -> std::string {
                for (const auto& m : convos.as_array().at(0).as_object().at("members").as_array()) {
                    if (m.as_object().at("id").as_string() == needle) {
                        return std::string{m.as_object().at("presence").as_string()};
                    }
                }
                return "missing";
            };
            CHECK(member_of(bob_convos, alice_id) == "online");
            ether::test::run(pool.exec("UPDATE sessions SET last_used_at = "
                                       "now() - interval '10 minutes' WHERE user_id = '" +
                                       alice_id + "'"));
            const auto away_convos =
                json::parse(send(s.port, http::verb::get, "/api/v1/messages", bob).body());
            CHECK(member_of(away_convos, alice_id) == "away");
            ether::test::run(pool.exec("UPDATE sessions SET last_used_at = NULL "
                                       "WHERE user_id = '" +
                                       alice_id + "'"));
            const auto gone_convos =
                json::parse(send(s.port, http::verb::get, "/api/v1/messages", bob).body());
            CHECK(member_of(gone_convos, alice_id) == "");

            // Away report beats fresh sync stamps...
            REQUIRE(send(s.port, http::verb::post, "/api/v1/presence", alice,
                         json::serialize(json::object{{"status", "away"}}))
                        .result_int() == 200);
            REQUIRE(send(s.port, http::verb::post, "/api/v1/messages/" + cid, alice,
                         json::serialize(json::object{{"body", "c3RhbXA="}, {"iv", "aXZ2"}}))
                        .result_int() == 201);
            const auto away_override =
                json::parse(send(s.port, http::verb::get, "/api/v1/messages", bob).body());
            CHECK(member_of(away_override, alice_id) == "away");
            CHECK(send(s.port, http::verb::post, "/api/v1/presence", alice,
                       json::serialize(json::object{{"status", "bogus"}}))
                      .result_int() == 400);
            // ...until a newer online report replaces it.
            REQUIRE(send(s.port, http::verb::post, "/api/v1/presence", alice,
                         json::serialize(json::object{{"status", "online"}}))
                        .result_int() == 200);
            const auto online_override =
                json::parse(send(s.port, http::verb::get, "/api/v1/messages", bob).body());
            CHECK(member_of(online_override, alice_id) == "online");
            // A stale override decays to the session ladder: with the
            // reporter gone (no sessions), the dot clears.
            ether::test::run(pool.exec("UPDATE users SET presence_at = "
                                       "now() - interval '31 minutes' WHERE id = '" +
                                       alice_id + "'"));
            ether::test::run(pool.exec("UPDATE sessions SET last_used_at = NULL WHERE user_id = '" +
                                       alice_id + "'"));
            const auto decayed =
                json::parse(send(s.port, http::verb::get, "/api/v1/messages", bob).body());
            CHECK(member_of(decayed, alice_id) == "");
            REQUIRE(send(s.port, http::verb::post, "/api/v1/presence", alice,
                         json::serialize(json::object{{"status", "online"}}))
                        .result_int() == 200);
        }
        // The recipient was notified about the message.
        {
            const auto notes =
                json::parse(send(s.port, http::verb::get, "/api/v1/notifications", bob).body())
                    .as_array();
            REQUIRE(notes.size() >= 1);
            CHECK(notes.at(0).as_object().at("kind").as_string() == "message");
            CHECK(notes.at(0).as_object().at("body").as_string().empty());
        }
        REQUIRE(send(s.port, http::verb::post, "/api/v1/messages/" + cid + "/read", bob, "{}")
                    .result_int() == 200);
        const auto after_read =
            json::parse(send(s.port, http::verb::get, "/api/v1/messages", bob).body()).as_array();
        CHECK(after_read.at(0).as_object().at("unread").as_int64() == 0);
        // Reading consumed the message notification, and the sender sees the
        // read receipt (read_at) to draw the seen check from.
        {
            const auto notes =
                json::parse(send(s.port, http::verb::get, "/api/v1/notifications", bob).body())
                    .as_array();
            bool message_note = false;
            for (const auto& note : notes) {
                if (note.as_object().at("kind").as_string() == "message")
                    message_note = true;
            }
            CHECK(!message_note);
        }
        // Chat notifications default on; muting chat stops them entirely.
        const auto count_message_notes = [&](const std::string& who) {
            int seen = 0;
            for (const auto& note :
                 json::parse(send(s.port, http::verb::get, "/api/v1/notifications", who).body())
                     .as_array()) {
                if (note.as_object().at("kind").as_string() == "message")
                    seen += 1;
            }
            return seen;
        };
        REQUIRE(send(s.port, http::verb::put, "/api/v1/notifications/prefs", bob,
                     json::serialize(json::object{{"chat", false}}))
                    .result_int() == 200);
        REQUIRE(send(s.port, http::verb::post, "/api/v1/messages/" + cid, alice,
                     json::serialize(json::object{{"body", "bXV0ZWQ="}, {"iv", "aXZ2"}}))
                    .result_int() == 201);
        CHECK(count_message_notes(bob) == 0);
        REQUIRE(send(s.port, http::verb::put, "/api/v1/notifications/prefs", bob,
                     json::serialize(json::object{{"chat", true}}))
                    .result_int() == 200);
        REQUIRE(send(s.port, http::verb::post, "/api/v1/messages/" + cid, alice,
                     json::serialize(json::object{{"body", "dW5tdXRlZA=="}, {"iv", "aXZ2"}}))
                    .result_int() == 201);
        CHECK(count_message_notes(bob) == 1);
        {
            const auto alice_convos =
                json::parse(send(s.port, http::verb::get, "/api/v1/messages", alice).body())
                    .as_array();
            const auto members = alice_convos.at(0).as_object().at("members").as_array();
            bool bob_read = false;
            for (const auto& member : members) {
                if (member.as_object().at("id").as_string() == bob_id &&
                    !member.as_object().at("read_at").as_string().empty()) {
                    bob_read = true;
                }
            }
            CHECK(bob_read);
        }

        // Strangers cannot read the conversation.
        CHECK(send(s.port, http::verb::get, "/api/v1/messages/" + cid, token).result_int() == 404);

        // Blocking cuts everything off: DM replies, new DMs, reshares.
        REQUIRE(send(s.port, http::verb::post, "/api/v1/blocks", bob,
                     json::serialize(json::object{{"username", "msg-a"}}))
                    .result_int() == 201);
        CHECK(send(s.port, http::verb::post, "/api/v1/messages/" + cid, alice,
                   json::serialize(json::object{{"body", "eW91IHRoZXJlPw=="}, {"iv", "aXZ2"}}))
                  .result_int() == 403);
        CHECK(send(s.port, http::verb::post, "/api/v1/messages", alice,
                   json::serialize(json::object{{"member_ids", json::array{bob_id}}}))
                  .result_int() == 403);
        const std::string sid = std::string{
            json::parse(
                send(s.port, http::verb::post, "/api/v1/spaces", alice,
                     json::serialize(json::object{{"name", "BlockedShare"}, {"kind", "files"}}))
                    .body())
                .as_object()
                .at("id")
                .as_string()};
        CHECK(send(s.port, http::verb::post, "/api/v1/grants", alice,
                   json::serialize(json::object{{"space_id", sid},
                                                {"principal_type", "user"},
                                                {"principal", "msg-b"},
                                                {"role", "viewer"}}))
                  .result_int() == 403);
        // Unblock restores sharing…
        REQUIRE(send(s.port, http::verb::delete_, "/api/v1/blocks/" + alice_id, bob).result_int() ==
                204);
        CHECK(send(s.port, http::verb::post, "/api/v1/grants", alice,
                   json::serialize(json::object{{"space_id", sid},
                                                {"principal_type", "user"},
                                                {"principal", "msg-b"},
                                                {"role", "viewer"}}))
                  .result_int() == 201);
        // …and the share invitation arrived with it — share notices always
        // deliver (they are how you learn a space exists) even though the
        // space itself starts notification-muted.
        const auto bob_notes =
            json::parse(send(s.port, http::verb::get, "/api/v1/notifications", bob).body())
                .as_array();
        bool saw_space_note = false;
        std::string note_id;
        for (const auto& note : bob_notes) {
            if (note.as_object().at("kind").as_string() == "space") {
                saw_space_note = true;
                note_id = std::string{note.as_object().at("id").as_string()};
            }
        }
        CHECK(saw_space_note);
        // Opening the shared space consumes the share notification, single
        // delete removes one row, and clearing removes the rest.
        REQUIRE(send(s.port, http::verb::get, "/api/v1/spaces/" + sid, bob).result_int() == 200);
        {
            const auto notes =
                json::parse(send(s.port, http::verb::get, "/api/v1/notifications", bob).body())
                    .as_array();
            bool space_note = false;
            for (const auto& note : notes) {
                if (note.as_object().at("kind").as_string() == "space")
                    space_note = true;
            }
            CHECK(!space_note);
        }
        REQUIRE(send(s.port, http::verb::delete_, "/api/v1/notifications/" + note_id, bob)
                    .result_int() == 404); // already consumed above
        // Seed a guaranteed leftover (a fresh share notification) so the
        // per-item delete path always runs instead of only when earlier
        // traffic happens to leave one behind.
        const auto probe = send(s.port, http::verb::post, "/api/v1/spaces", alice,
                                json::serialize(json::object{{"name", "note-probe"}}));
        REQUIRE(probe.result_int() == 201);
        const std::string probe_sid =
            std::string{json::parse(probe.body()).as_object().at("id").as_string()};
        REQUIRE(send(s.port, http::verb::post, "/api/v1/grants", alice,
                     json::serialize(json::object{{"space_id", probe_sid},
                                                  {"principal_type", "user"},
                                                  {"principal", "msg-b"},
                                                  {"role", "viewer"}}))
                    .result_int() == 201);
        const auto remaining =
            json::parse(send(s.port, http::verb::get, "/api/v1/notifications", bob).body())
                .as_array();
        REQUIRE(!remaining.empty());
        const std::string leftover = std::string{remaining.at(0).as_object().at("id").as_string()};
        REQUIRE(send(s.port, http::verb::delete_, "/api/v1/notifications/" + leftover, bob)
                    .result_int() == 204);
        // Someone else's notification is not theirs to delete.
        CHECK(send(s.port, http::verb::delete_, "/api/v1/notifications/" + leftover, alice)
                  .result_int() == 404);
        REQUIRE(send(s.port, http::verb::delete_, "/api/v1/notifications", bob).result_int() ==
                204);
        CHECK(json::parse(send(s.port, http::verb::get, "/api/v1/notifications", bob).body())
                  .as_array()
                  .empty());
    }

    SECTION("deleting a shared space clears it from shares") {
        REQUIRE(
            send(s.port, http::verb::post, "/api/v1/auth/register", "",
                 json::serialize(json::object{{"username", "del-a"}, {"password", "del pass 1"}}))
                .result_int() == 201);
        REQUIRE(
            send(s.port, http::verb::post, "/api/v1/auth/register", "",
                 json::serialize(json::object{{"username", "del-b"}, {"password", "del pass 2"}}))
                .result_int() == 201);
        const std::string alice = login_token(s.port, "del-a", "del pass 1");
        const std::string bob = login_token(s.port, "del-b", "del pass 2");
        const std::string sid = std::string{
            json::parse(send(s.port, http::verb::post, "/api/v1/spaces", alice,
                             json::serialize(json::object{{"name", "Doomed"}, {"kind", "files"}}))
                            .body())
                .as_object()
                .at("id")
                .as_string()};
        REQUIRE(send(s.port, http::verb::post, "/api/v1/grants", alice,
                     json::serialize(json::object{{"space_id", sid},
                                                  {"principal_type", "user"},
                                                  {"principal", "del-b"},
                                                  {"role", "viewer"}}))
                    .result_int() == 201);
        const auto shared = [&] {
            return json::parse(send(s.port, http::verb::get, "/api/v1/shared-with-me", bob).body())
                .as_array()
                .size();
        };
        REQUIRE(shared() == 1);
        REQUIRE(send(s.port, http::verb::delete_, "/api/v1/spaces/" + sid, alice).result_int() ==
                204);
        // The grantee's shared list drops it and a notification explains why.
        CHECK(shared() == 0);
        const auto notes =
            json::parse(send(s.port, http::verb::get, "/api/v1/notifications", bob).body())
                .as_array();
        bool saw_deleted_note = false;
        for (const auto& note : notes) {
            const auto& obj = note.as_object();
            if (obj.at("kind").as_string() == "space" &&
                obj.at("title").as_string().find("deleted") != std::string::npos) {
                saw_deleted_note = true;
            }
        }
        CHECK(saw_deleted_note);
    }

    SECTION("office: wopi host serves the editor protocol") {
        for (const auto& [user, password] :
             std::array{std::pair{"wopi-a", "wopi pass 1"}, std::pair{"wopi-b", "wopi pass 2"},
                        std::pair{"wopi-c", "wopi pass 3"}}) {
            REQUIRE(send(s.port, http::verb::post, "/api/v1/auth/register", "",
                         json::serialize(json::object{{"username", user}, {"password", password}}))
                        .result_int() == 201);
        }
        const std::string alice = login_token(s.port, "wopi-a", "wopi pass 1");
        const std::string bob = login_token(s.port, "wopi-b", "wopi pass 2");
        const std::string carol = login_token(s.port, "wopi-c", "wopi pass 3");
        REQUIRE(!alice.empty());
        REQUIRE(!bob.empty());
        REQUIRE(!carol.empty());

        const std::string sid = std::string{
            json::parse(send(s.port, http::verb::post, "/api/v1/spaces", alice,
                             json::serialize(json::object{{"name", "Docs"}, {"kind", "office"}}))
                            .body())
                .as_object()
                .at("id")
                .as_string()};
        REQUIRE(send(s.port, http::verb::post, "/api/v1/grants", alice,
                     json::serialize(json::object{{"space_id", sid},
                                                  {"principal_type", "user"},
                                                  {"principal", "wopi-b"},
                                                  {"role", "viewer"}}))
                    .result_int() == 201);
        REQUIRE(send(s.port, http::verb::post, "/api/v1/grants", alice,
                     json::serialize(json::object{{"space_id", sid},
                                                  {"principal_type", "user"},
                                                  {"principal", "wopi-c"},
                                                  {"role", "editor"}}))
                    .result_int() == 201);

        const auto as_bytes = [](std::string_view text) {
            return std::vector<std::byte>{reinterpret_cast<const std::byte*>(text.data()),
                                          reinterpret_cast<const std::byte*>(text.data()) +
                                              text.size()};
        };
        const std::string nid =
            upload_file(s.port, alice, sid, "notes.docx", as_bytes("first draft"));

        const auto mint = [&](const std::string& who) {
            const auto res = send(s.port, http::verb::post, "/api/v1/office/tokens", who,
                                  json::serialize(json::object{{"node_id", nid}}));
            REQUIRE(res.result_int() == 200);
            return std::string{json::parse(res.body()).as_object().at("token").as_string()};
        };
        const std::string alice_token = mint(alice);
        const std::string bob_token = mint(bob);
        const std::string carol_token = mint(carol);

        // CheckFileInfo follows the live grant, not the mint-time bit.
        const auto info = json::parse(send(s.port, http::verb::get,
                                           "/wopi/files/" + nid + "?access_token=" + alice_token)
                                          .body())
                              .as_object();
        CHECK(info.at("BaseFileName").as_string() == "notes.docx");
        CHECK(info.at("FileExtension").as_string() == ".docx");
        CHECK(info.at("UserCanWrite").as_bool());
        CHECK(info.at("SupportsLocks").as_bool());
        const auto viewer = json::parse(send(s.port, http::verb::get,
                                             "/wopi/files/" + nid + "?access_token=" + bob_token)
                                            .body())
                                .as_object();
        CHECK_FALSE(viewer.at("UserCanWrite").as_bool());
        CHECK(viewer.at("ReadOnly").as_bool());

        CHECK(send(s.port, http::verb::get, "/wopi/files/" + nid + "?access_token=garbage")
                  .result_int() == 401);
        CHECK(send(s.port, http::verb::get, "/wopi/files/" + nid).result_int() == 401);

        // Contents round-trip as bytes with an office content type.
        const auto contents = send(s.port, http::verb::get,
                                   "/wopi/files/" + nid + "/contents?access_token=" + alice_token);
        REQUIRE(contents.result_int() == 200);
        CHECK(contents.body() == "first draft");
        CHECK(contents[http::field::content_type] ==
              "application/vnd.openxmlformats-officedocument.wordprocessingml.document");

        // PutFile lands as a new node version on the spec's /contents
        // endpoint (where OnlyOffice and Collabora POST saves).
        const auto put =
            send_with_headers(s.port, http::verb::post,
                              "/wopi/files/" + nid + "/contents?access_token=" + alice_token,
                              {{"X-WOPI-Override", "PUT"}}, "second draft");
        REQUIRE(put.result_int() == 200);
        CHECK(!put["X-WOPI-ItemVersion"].empty());
        CHECK(send(s.port, http::verb::get,
                   "/wopi/files/" + nid + "/contents?access_token=" + alice_token)
                  .body() == "second draft");
        CHECK(json::parse(
                  send(s.port, http::verb::get, "/api/v1/nodes/" + nid + "/versions", alice).body())
                  .as_array()
                  .size() == 2);
        // Viewer tokens are read-only end to end.
        CHECK(send_with_headers(s.port, http::verb::post,
                                "/wopi/files/" + nid + "/contents?access_token=" + bob_token,
                                {{"X-WOPI-Override", "PUT"}}, "nope")
                  .result_int() == 403);

        // Locks are cooperative and reject foreign writers.
        CHECK(send_with_headers(s.port, http::verb::post,
                                "/wopi/files/" + nid + "?access_token=" + alice_token,
                                {{"X-WOPI-Override", "LOCK"}, {"X-WOPI-Lock", "lock-1"}})
                  .result_int() == 200);
        const auto lock_state = send_with_headers(
            s.port, http::verb::post, "/wopi/files/" + nid + "?access_token=" + bob_token,
            {{"X-WOPI-Override", "GET_LOCK"}});
        CHECK(lock_state.result_int() == 200);
        CHECK(lock_state["X-WOPI-Lock"] == "lock-1");
        const auto stolen = send_with_headers(
            s.port, http::verb::post, "/wopi/files/" + nid + "?access_token=" + carol_token,
            {{"X-WOPI-Override", "LOCK"}, {"X-WOPI-Lock", "lock-2"}});
        REQUIRE(stolen.result_int() == 409);
        CHECK(stolen["X-WOPI-Lock"] == "lock-1");
        // A writer cannot save under someone else's lock; the holder can.
        CHECK(send_with_headers(s.port, http::verb::post,
                                "/wopi/files/" + nid + "/contents?access_token=" + carol_token,
                                {{"X-WOPI-Override", "PUT"}}, "snuck in")
                  .result_int() == 409);
        CHECK(send_with_headers(s.port, http::verb::post,
                                "/wopi/files/" + nid + "?access_token=" + alice_token,
                                {{"X-WOPI-Override", "PUT"}}, "third draft")
                  .result_int() == 200);
        CHECK(send_with_headers(s.port, http::verb::post,
                                "/wopi/files/" + nid + "?access_token=" + alice_token,
                                {{"X-WOPI-Override", "UNLOCK"}, {"X-WOPI-Lock", "wrong"}})
                  .result_int() == 409);
        CHECK(send_with_headers(s.port, http::verb::post,
                                "/wopi/files/" + nid + "?access_token=" + alice_token,
                                {{"X-WOPI-Override", "UNLOCK"}, {"X-WOPI-Lock", "lock-1"}})
                  .result_int() == 200);
        const auto unlocked = send_with_headers(
            s.port, http::verb::post, "/wopi/files/" + nid + "?access_token=" + alice_token,
            {{"X-WOPI-Override", "GET_LOCK"}});
        CHECK(unlocked["X-WOPI-Lock"].empty());

        // Minting is membership-gated; editor-info needs the [office] config.
        CHECK(send(s.port, http::verb::post, "/api/v1/office/tokens", token,
                   json::serialize(json::object{{"node_id", nid}}))
                  .result_int() == 403);
        CHECK(send(s.port, http::verb::get, "/api/v1/office/editor-info?ext=docx", alice)
                  .result_int() == 503);
    }

    SECTION("chat e2ee: identities and key eras") {
        for (const auto& [user, password] :
             std::array{std::pair{"e2ee-a", "e2ee pass 1"}, std::pair{"e2ee-b", "e2ee pass 2"},
                        std::pair{"e2ee-c", "e2ee pass 3"}}) {
            REQUIRE(send(s.port, http::verb::post, "/api/v1/auth/register", "",
                         json::serialize(json::object{{"username", user}, {"password", password}}))
                        .result_int() == 201);
        }
        const std::string alice = login_token(s.port, "e2ee-a", "e2ee pass 1");
        const std::string bob = login_token(s.port, "e2ee-b", "e2ee pass 2");
        const std::string carol = login_token(s.port, "e2ee-c", "e2ee pass 3");
        REQUIRE(!alice.empty());
        REQUIRE(!bob.empty());
        REQUIRE(!carol.empty());
        const auto me_id = [&](const std::string& who) {
            return std::string{json::parse(send(s.port, http::verb::get, "/api/v1/me", who).body())
                                   .as_object()
                                   .at("id")
                                   .as_string()};
        };
        const std::string alice_id = me_id(alice);
        const std::string bob_id = me_id(bob);
        const std::string carol_id = me_id(carol);

        // Identity: 404 before creation, opaque round-trip, re-seal overwrites.
        CHECK(send(s.port, http::verb::get, "/api/v1/chat/identity", alice).result_int() == 404);
        REQUIRE(
            send(s.port, http::verb::put, "/api/v1/chat/identity", alice,
                 json::serialize(json::object{
                     {"public_key", json::string(kSpkiA)}, {"blob", "YmxvYjE="}, {"iv", "aXYx"}}))
                .result_int() == 200);
        auto identity =
            json::parse(send(s.port, http::verb::get, "/api/v1/chat/identity", alice).body())
                .as_object();
        CHECK(identity.at("public_key").as_string() == kSpkiA);
        CHECK(identity.at("blob").as_string() == "YmxvYjE=");
        // A vault rekey re-seals the same public key under the new vault key.
        REQUIRE(
            send(s.port, http::verb::put, "/api/v1/chat/identity", alice,
                 json::serialize(json::object{
                     {"public_key", json::string(kSpkiA)}, {"blob", "YmxvYjI="}, {"iv", "aXYy"}}))
                .result_int() == 200);
        identity = json::parse(send(s.port, http::verb::get, "/api/v1/chat/identity", alice).body())
                       .as_object();
        CHECK(identity.at("blob").as_string() == "YmxvYjI=");
        CHECK(send(s.port, http::verb::put, "/api/v1/chat/identity", bob,
                   json::serialize(
                       json::object{{"public_key", ""}, {"blob", "Yg=="}, {"iv", "dg=="}}))
                  .result_int() == 400);
        // Chat keys are always vault-sealed: no device-only identities.
        CHECK(send(s.port, http::verb::put, "/api/v1/chat/identity", bob,
                   json::serialize(json::object{
                       {"public_key", json::string(kSpkiB)}, {"blob", ""}, {"iv", "aXYx"}}))
                  .result_int() == 400);
        CHECK(send(s.port, http::verb::put, "/api/v1/chat/identity", bob,
                   json::serialize(json::object{
                       {"public_key", json::string(kSpkiB)}, {"blob", "Yg=="}, {"iv", ""}}))
                  .result_int() == 400);
        // Only real ECDH P-256 SPKIs register: junk keys would fail at every
        // peer's importKey and poison the member list.
        CHECK(send(s.port, http::verb::put, "/api/v1/chat/identity", bob,
                   json::serialize(
                       json::object{{"public_key", "cHViLWI="}, {"blob", "Yg=="}, {"iv", "aXYx"}}))
                  .result_int() == 400);
        REQUIRE(
            send(s.port, http::verb::put, "/api/v1/chat/identity", bob,
                 json::serialize(json::object{
                     {"public_key", json::string(kSpkiB)}, {"blob", "YmxvYg=="}, {"iv", "aXZ2"}}))
                .result_int() == 200);

        // Conversation: nobody messages an account without a chat key.
        CHECK(send(s.port, http::verb::post, "/api/v1/messages", alice,
                   json::serialize(json::object{{"member_ids", json::array{carol_id}}}))
                  .result_int() == 404);
        const std::string cid = std::string{
            json::parse(send(s.port, http::verb::post, "/api/v1/messages", alice,
                             json::serialize(json::object{{"member_ids", json::array{bob_id}}}))
                            .body())
                .as_object()
                .at("id")
                .as_string()};
        const auto member_keys =
            json::parse(send(s.port, http::verb::get,
                             "/api/v1/conversations/" + cid + "/member-keys", alice)
                            .body())
                .as_array();
        REQUIRE(member_keys.size() == 2);
        CHECK(send(s.port, http::verb::get, "/api/v1/conversations/" + cid + "/member-keys", carol)
                  .result_int() == 404);
        CHECK(send(s.port, http::verb::get, "/api/v1/conversations/" + cid + "/keys", carol)
                  .result_int() == 404);
        // Adding a keyless member is refused the same way.
        CHECK(send(s.port, http::verb::post, "/api/v1/messages/" + cid + "/members", alice,
                   json::serialize(json::object{{"user_id", carol_id}}))
                  .result_int() == 404);
        REQUIRE(
            send(s.port, http::verb::put, "/api/v1/chat/identity", carol,
                 json::serialize(json::object{
                     {"public_key", json::string(kSpkiC)}, {"blob", "Y2Fyb2w="}, {"iv", "aXZj"}}))
                .result_int() == 200);

        // Key eras: replace seeds era 0, extend appends era 1 keeping the old
        // wraps, replace hard-cuts everything but the new era. The server
        // numbers eras and echoes the one it assigned.
        const auto bags =
            json::array{json::object{{"user_id", alice_id}, {"blob", "QQ=="}, {"iv", "MQ=="}},
                        json::object{{"user_id", bob_id}, {"blob", "Qg=="}, {"iv", "Mg=="}}};
        const auto put_keys = [&](const std::string& who, const json::value& body) {
            return send(s.port, http::verb::put, "/api/v1/conversations/" + cid + "/keys", who,
                        json::serialize(body));
        };
        const auto stale_of = [&](const std::string& who) {
            for (const auto& c :
                 json::parse(send(s.port, http::verb::get, "/api/v1/messages", who).body())
                     .as_array()) {
                if (c.as_object().at("id").as_string() == cid) {
                    return c.as_object().at("keys_stale").as_bool();
                }
            }
            return false;
        };
        auto res = put_keys(alice, json::object{{"bags", bags}});
        REQUIRE(res.result_int() == 200);
        CHECK(json::parse(res.body()).as_object().at("generation").as_int64() == 0);
        // Each bag carries its wrapper's public key: members unwrap eras whose
        // wrapper has left without depending on the member list.
        auto with_wrapper_key =
            json::parse(
                send(s.port, http::verb::get, "/api/v1/conversations/" + cid + "/keys", bob).body())
                .as_array();
        REQUIRE(with_wrapper_key.size() == 2);
        CHECK(with_wrapper_key.at(0).as_object().at("wrapped_by_key").as_string() == kSpkiA);
        CHECK(put_keys(bob, json::object{{"bags", json::array{json::object{{"user_id", carol_id},
                                                                           {"blob", "Qw=="},
                                                                           {"iv", "Mw=="}}}}})
                  .result_int() == 400); // non-member target
        // Coverage: partial or duplicated writes would lock someone out of
        // the new era, so any mode is refused unless bags map 1:1 to members.
        CHECK(put_keys(alice, json::object{{"bags", json::array{bags.at(0)}}}).result_int() == 400);
        CHECK(put_keys(alice, json::object{{"bags", json::array{bags.at(0), bags.at(0)}},
                                           {"mode", "extend"}})
                  .result_int() == 400);
        res = put_keys(alice, json::object{{"bags", bags}, {"mode", "extend"}});
        REQUIRE(res.result_int() == 200);
        CHECK(json::parse(res.body()).as_object().at("generation").as_int64() == 1);
        auto bob_bags =
            json::parse(
                send(s.port, http::verb::get, "/api/v1/conversations/" + cid + "/keys", bob).body())
                .as_array();
        REQUIRE(bob_bags.size() == 4); // both eras kept: history survives adds
        CHECK(bob_bags.at(0).as_object().at("generation").as_int64() == 0);
        CHECK(bob_bags.at(2).as_object().at("generation").as_int64() == 1);
        CHECK(bob_bags.at(0).as_object().at("wrapped_by").as_string() == alice_id);
        res = put_keys(alice, json::object{{"bags", bags}, {"mode", "replace"}});
        REQUIRE(res.result_int() == 200);
        CHECK(json::parse(res.body()).as_object().at("generation").as_int64() == 2);
        bob_bags =
            json::parse(
                send(s.port, http::verb::get, "/api/v1/conversations/" + cid + "/keys", bob).body())
                .as_array();
        REQUIRE(bob_bags.size() == 2); // the hard cut: only the new era remains
        CHECK(bob_bags.at(0).as_object().at("generation").as_int64() == 2);
        CHECK(put_keys(alice, json::object{{"bags", bags}, {"mode", "wat"}}).result_int() == 400);

        // Messages are opaque blobs end to end; iv is mandatory and each one
        // carries the era its sender sealed it under.
        CHECK(send(s.port, http::verb::post, "/api/v1/messages/" + cid, alice,
                   json::serialize(json::object{{"body", "no iv"}}))
                  .result_int() == 400);
        CHECK(send(s.port, http::verb::post, "/api/v1/messages/" + cid, alice,
                   json::serialize(json::object{
                       {"body", "c3VwZXIgc2VjcmV0"}, {"iv", "aXY5"}, {"key_generation", 99}}))
                  .result_int() == 400); // no such era
        // A stale era cannot send either: the replace cut deleted eras 0 and
        // 1, so ciphertext tagged them would be unreadable forever.
        CHECK(send(s.port, http::verb::post, "/api/v1/messages/" + cid, alice,
                   json::serialize(
                       json::object{{"body", "c3RhbGU="}, {"iv", "aXY1"}, {"key_generation", 1}}))
                  .result_int() == 400);
        CHECK(send(s.port, http::verb::post, "/api/v1/messages/" + cid, alice,
                   json::serialize(
                       json::object{{"body", "c3RhbGU="}, {"iv", "aXY1"}, {"key_generation", 0}}))
                  .result_int() == 400);
        REQUIRE(send(s.port, http::verb::post, "/api/v1/messages/" + cid, alice,
                     json::serialize(json::object{
                         {"body", "c3VwZXIgc2VjcmV0"}, {"iv", "aXY5"}, {"key_generation", 2}}))
                    .result_int() == 201);
        // Omitted key_generation (the tray) lands on the current era.
        REQUIRE(send(s.port, http::verb::post, "/api/v1/messages/" + cid, bob,
                     json::serialize(json::object{{"body", "Ym9iIHNheXM="}, {"iv", "aXY4"}}))
                    .result_int() == 201);

        // Group growth: add a member, then rotate — the newcomer is wrapped
        // only for the fresh era (no history); the add flags the eras stale
        // until a key holder rotates.
        REQUIRE(send(s.port, http::verb::post, "/api/v1/messages/" + cid + "/members", alice,
                     json::serialize(json::object{{"user_id", carol_id}}))
                    .result_int() == 200);
        CHECK(stale_of(alice));
        CHECK(stale_of(bob));
        const auto grown_keys =
            json::parse(send(s.port, http::verb::get,
                             "/api/v1/conversations/" + cid + "/member-keys", alice)
                            .body())
                .as_array();
        REQUIRE(grown_keys.size() == 3);
        const auto extend_bags =
            json::array{json::object{{"user_id", alice_id}, {"blob", "QQ=="}, {"iv", "MQ=="}},
                        json::object{{"user_id", bob_id}, {"blob", "Qg=="}, {"iv", "Mg=="}},
                        json::object{{"user_id", carol_id}, {"blob", "Qw=="}, {"iv", "Mw=="}}};
        res = put_keys(alice, json::object{{"bags", extend_bags}, {"mode", "extend"}});
        REQUIRE(res.result_int() == 200);
        CHECK(json::parse(res.body()).as_object().at("generation").as_int64() == 3);
        CHECK(!stale_of(alice)); // the covered rotation cleared the flag
        CHECK(!stale_of(bob));
        bob_bags =
            json::parse(
                send(s.port, http::verb::get, "/api/v1/conversations/" + cid + "/keys", bob).body())
                .as_array();
        REQUIRE(bob_bags.size() == 5); // era 2 (2 bags) + era 3 (3 bags)
        CHECK(bob_bags.at(0).as_object().at("generation").as_int64() == 2);
        CHECK(bob_bags.at(2).as_object().at("generation").as_int64() == 3);
        // The pre-extend era no longer sends; the extended one does.
        CHECK(send(s.port, http::verb::post, "/api/v1/messages/" + cid, alice,
                   json::serialize(
                       json::object{{"body", "c3RhbGU="}, {"iv", "aXY1"}, {"key_generation", 2}}))
                  .result_int() == 400);
        REQUIRE(send(s.port, http::verb::post, "/api/v1/messages/" + cid, alice,
                     json::serialize(json::object{{"body", "Zm9yIGNhcm9s"}, {"iv", "aXY2"}}))
                    .result_int() == 201);

        // A conversation with no key bags has no current era: a send would be
        // sealed-on-arrival (vacuous era 0 nothing can unwrap), so both the
        // tagged and the omitted-generation forms are refused. The grown group
        // holds both users but is not their DM: the create makes a fresh one.
        const std::string bare_cid = std::string{
            json::parse(send(s.port, http::verb::post, "/api/v1/messages", alice,
                             json::serialize(json::object{{"member_ids", json::array{carol_id}}}))
                            .body())
                .as_object()
                .at("id")
                .as_string()};
        CHECK(bare_cid != cid);
        CHECK(send(s.port, http::verb::post, "/api/v1/messages/" + bare_cid, alice,
                   json::serialize(
                       json::object{{"body", "c2VhbGVk"}, {"iv", "aXY3"}, {"key_generation", 0}}))
                  .result_int() == 400);
        CHECK(send(s.port, http::verb::post, "/api/v1/messages/" + bare_cid, alice,
                   json::serialize(json::object{{"body", "c2VhbGVk"}, {"iv", "aXY3"}}))
                  .result_int() == 400);
        const auto rows =
            json::parse(send(s.port, http::verb::get, "/api/v1/messages/" + cid, bob).body())
                .as_array();
        REQUIRE(rows.size() == 3);
        CHECK(rows.at(0).as_object().at("body").as_string() == "c3VwZXIgc2VjcmV0");
        CHECK(rows.at(0).as_object().at("iv").as_string() == "aXY5");
        CHECK(rows.at(0).as_object().at("key_generation").as_int64() == 2);
        CHECK(rows.at(1).as_object().at("key_generation").as_int64() == 2);
        CHECK(rows.at(2).as_object().at("key_generation").as_int64() == 3);

        // Leaving drops the leaver's wraps and flags the eras stale (the
        // leaver walked away holding the era key). Bob's era stays behind
        // wrapped by him so the history still opens.
        REQUIRE(put_keys(bob, json::object{{"bags", extend_bags}}).result_int() == 200);
        CHECK(!stale_of(alice)); // bob's covered write cleared it
        REQUIRE(send(s.port, http::verb::delete_, "/api/v1/messages/" + cid, bob).result_int() ==
                204);
        CHECK(stale_of(alice));
        CHECK(stale_of(carol));
        // Alice rotates (extend — history survives for those still here);
        // the flag clears and the leaver's key stops decrypting the future.
        const auto pair_bags =
            json::array{json::object{{"user_id", alice_id}, {"blob", "QQ=="}, {"iv", "MQ=="}},
                        json::object{{"user_id", carol_id}, {"blob", "Qw=="}, {"iv", "Mw=="}}};
        REQUIRE(
            put_keys(alice, json::object{{"bags", pair_bags}, {"mode", "extend"}}).result_int() ==
            200);
        CHECK(!stale_of(alice));
        CHECK(!stale_of(carol));
        bob_bags = json::parse(send(s.port, http::verb::get,
                                    "/api/v1/conversations/" + cid + "/keys", alice)
                                   .body())
                       .as_array();
        // The rotate kept history (old eras) and bob's era now covers only
        // the members that remain.
        bool saw_bob_era_alice = false;
        for (const auto& bag : bob_bags) {
            if (bag.as_object().at("wrapped_by").as_string() == bob_id) {
                saw_bob_era_alice = true;
                CHECK(bag.as_object().at("wrapped_by_key").as_string() == kSpkiB);
            }
            CHECK(bag.as_object().at("user_id").as_string() != bob_id);
        }
        CHECK(saw_bob_era_alice);
        REQUIRE(send(s.port, http::verb::get, "/api/v1/messages", alice).body().find(cid) !=
                std::string::npos);
        REQUIRE(send(s.port, http::verb::delete_, "/api/v1/messages/" + cid, alice).result_int() ==
                204);
        CHECK(send(s.port, http::verb::get, "/api/v1/messages/" + cid, alice).result_int() == 404);
    }

    SECTION("chunk routes: no plaintext reads, HEAD is access-scoped") {
        for (const auto& [user, password] :
             std::array{std::pair{"chunk-a", "chunk pass 1"}, std::pair{"chunk-b", "chunk pass 2"},
                        std::pair{"chunk-c", "chunk pass 3"}}) {
            REQUIRE(send(s.port, http::verb::post, "/api/v1/auth/register", "",
                         json::serialize(json::object{{"username", user}, {"password", password}}))
                        .result_int() == 201);
        }
        const std::string owner = login_token(s.port, "chunk-a", "chunk pass 1");
        const std::string other = login_token(s.port, "chunk-b", "chunk pass 2");
        const std::string mate = login_token(s.port, "chunk-c", "chunk pass 3");
        REQUIRE(!owner.empty());
        REQUIRE(!other.empty());
        REQUIRE(!mate.empty());
        const std::string sid = std::string{
            json::parse(send(s.port, http::verb::post, "/api/v1/spaces", owner,
                             json::serialize(json::object{{"name", "Chunky"}, {"kind", "files"}}))
                            .body())
                .as_object()
                .at("id")
                .as_string()};
        const std::string hash = std::string{
            json::parse(send(s.port, http::verb::post, "/api/v1/chunks", owner, "ether").body())
                .as_object()
                .at("hash")
                .as_string()};
        REQUIRE(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/nodes", owner,
                     json::serialize(json::object{
                         {"name", "secret.txt"},
                         {"kind", "file"},
                         {"size", 5},
                         {"chunks",
                          json::array{json::object{{"hash", hash}, {"size", 5}, {"offset", 0}}}}}))
                    .result_int() == 201);
        // The content GET is gone: the path answers 405 to reads — downloads
        // go through node routes with access checks.
        CHECK(send(s.port, http::verb::get, "/api/v1/chunks/" + hash, owner).result_int() == 405);
        // HEAD: the owner probes their chunk, a stranger learns nothing, and
        // a granted viewer may probe (sync clients skip re-uploads they can
        // already read).
        CHECK(send(s.port, http::verb::head, "/api/v1/chunks/" + hash, owner).result_int() == 200);
        CHECK(send(s.port, http::verb::head, "/api/v1/chunks/" + hash, other).result_int() == 404);
        REQUIRE(send(s.port, http::verb::post, "/api/v1/grants", owner,
                     json::serialize(json::object{{"space_id", sid},
                                                  {"principal_type", "user"},
                                                  {"principal", "chunk-c"},
                                                  {"role", "viewer"}}))
                    .result_int() == 201);
        CHECK(send(s.port, http::verb::head, "/api/v1/chunks/" + hash, mate).result_int() == 200);
        // An unknown hash stays a clean miss for everyone.
        CHECK(send(s.port, http::verb::head, "/api/v1/chunks/deadbeef", owner).result_int() == 404);
    }

    SECTION("password vault: zero-knowledge storage and master rules") {
        REQUIRE(
            send(s.port, http::verb::post, "/api/v1/auth/register", "",
                 json::serialize(json::object{{"username", "vault"}, {"password", "vault pass 1"}}))
                .result_int() == 201);
        const std::string vid = login_token(s.port, "vault", "vault pass 1");
        REQUIRE(!vid.empty());

        CHECK(send(s.port, http::verb::get, "/api/v1/vault", vid).result_int() == 404);

        // Zero-knowledge: the password never travels, so any payload creates
        // the vault — there is no server-side "must differ from login"
        // rule to satisfy, only the client's own hint. Only ciphertext is
        // stored; the recovery wrap (code-derived key sealing the raw vault
        // key) is more opaque ciphertext as far as the server is concerned.
        REQUIRE(
            send(s.port, http::verb::post, "/api/v1/vault", vid,
                 json::serialize(json::object{{"name", "My vault"},
                                              {"salt", "aabbccdd"},
                                              {"iterations", 600000},
                                              {"check_blob", "iv:ct"},
                                              {"recovery_salt", "99887766"},
                                              {"recovery_blob", R"({"blob":"cjE=","iv":"cnI="})"}}))
                .result_int() == 201);
        CHECK(send(s.port, http::verb::post, "/api/v1/vault", vid,
                   json::serialize(json::object{{"name", "Second"},
                                                {"salt", "eeff"},
                                                {"iterations", 600000},
                                                {"check_blob", "x"}}))
                  .result_int() == 409);

        const auto meta = send(s.port, http::verb::get, "/api/v1/vault", vid);
        REQUIRE(meta.result_int() == 200);
        const auto meta_obj = json::parse(meta.body()).as_object();
        CHECK(meta_obj.at("salt").as_string() == "aabbccdd");
        CHECK(meta_obj.at("iterations").as_int64() == 600000);
        CHECK(meta_obj.at("recovery_salt").as_string() == "99887766");
        CHECK(meta_obj.at("recovery_blob").as_string() == R"({"blob":"cjE=","iv":"cnI="})");

        // Items round-trip as opaque blobs; strangers see nothing.
        const auto item = send(s.port, http::verb::post, "/api/v1/vault/items", vid,
                               json::serialize(json::object{{"blob", "YmxvYjE="}, {"iv", "aXZ2"}}));
        REQUIRE(item.result_int() == 201);
        const std::string item_id =
            std::string{json::parse(item.body()).as_object().at("id").as_string()};
        const auto items = send(s.port, http::verb::get, "/api/v1/vault/items", vid);
        REQUIRE(items.result_int() == 200);
        CHECK(json::parse(items.body()).as_array().size() == 1);
        CHECK(send(s.port, http::verb::get, "/api/v1/vault/items", token).result_int() == 200);
        CHECK(json::parse(send(s.port, http::verb::get, "/api/v1/vault/items", token).body())
                  .as_array()
                  .empty());

        // Folders: sealed names the server never sees, entries assigned to
        // them, rename, and a delete that unfiles its entries.
        const auto folder =
            send(s.port, http::verb::post, "/api/v1/vault/folders", vid,
                 json::serialize(json::object{{"name_blob", "TmFtZTE="}, {"name_iv", "Zm92"}}));
        REQUIRE(folder.result_int() == 201);
        const std::string folder_id =
            std::string{json::parse(folder.body()).as_object().at("id").as_string()};
        CHECK(send(s.port, http::verb::post, "/api/v1/vault/folders", token,
                   json::serialize(json::object{{"name_blob", "Tg=="}, {"name_iv", "eA=="}}))
                  .result_int() == 404); // stranger has no vault
        CHECK(
            send(s.port, http::verb::put, "/api/v1/vault/folders/" + folder_id, vid,
                 json::serialize(json::object{{"name_blob", "UmVuYW1lZA=="}, {"name_iv", "Zm92"}}))
                .result_int() == 200);
        CHECK(send(s.port, http::verb::put, "/api/v1/vault/items/" + item_id, vid,
                   json::serialize(json::object{
                       {"blob", "YmxvYjI="}, {"iv", "aXZ2"}, {"folder_id", folder_id}}))
                  .result_int() == 200);
        CHECK(send(s.port, http::verb::put, "/api/v1/vault/items/" + item_id, vid,
                   json::serialize(
                       json::object{{"blob", "YmxvYjI="},
                                    {"iv", "aXZ2"},
                                    {"folder_id", "00000000-0000-0000-0000-000000000000"}}))
                  .result_int() == 400); // folder from another vault
        const auto filed = send(s.port, http::verb::get, "/api/v1/vault/items", vid);
        CHECK(json::parse(filed.body()).as_array().at(0).as_object().at("folder_id").as_string() ==
              folder_id);
        // An item update without folder_id leaves the folder untouched.
        REQUIRE(send(s.port, http::verb::put, "/api/v1/vault/items/" + item_id, vid,
                     json::serialize(json::object{{"blob", "YmxvYjI="}, {"iv", "aXZ2"}}))
                    .result_int() == 200);
        CHECK(json::parse(send(s.port, http::verb::get, "/api/v1/vault/items", vid).body())
                  .as_array()
                  .at(0)
                  .as_object()
                  .at("folder_id")
                  .as_string() == folder_id);
        // Deleting the folder keeps the entry — it becomes unfiled.
        REQUIRE(send(s.port, http::verb::delete_, "/api/v1/vault/folders/" + folder_id, vid)
                    .result_int() == 204);
        CHECK(send(s.port, http::verb::delete_, "/api/v1/vault/folders/" + folder_id, vid)
                  .result_int() == 404);
        CHECK(json::parse(send(s.port, http::verb::get, "/api/v1/vault/items", vid).body())
                  .as_array()
                  .at(0)
                  .as_object()
                  .at("folder_id")
                  .is_null());

        REQUIRE(send(s.port, http::verb::put, "/api/v1/vault/items/" + item_id, vid,
                     json::serialize(json::object{{"blob", "YmxvYjI="}, {"iv", "aXZ2"}}))
                    .result_int() == 200);
        CHECK(send(s.port, http::verb::put, "/api/v1/vault/items/" + item_id, token,
                   json::serialize(json::object{{"blob", "eA=="}, {"iv", "aXZ2"}}))
                  .result_int() == 404);

        // Rekey swaps the KDF params and item blobs atomically — and folder
        // names, sealed under the same key, travel in the same shot (a
        // foreign folder id in the array is a no-op, not an error).
        const auto folder2 =
            send(s.port, http::verb::post, "/api/v1/vault/folders", vid,
                 json::serialize(json::object{{"name_blob", "Rm9sZDE="}, {"name_iv", "ZnY="}}));
        REQUIRE(folder2.result_int() == 201);
        const std::string folder2_id =
            std::string{json::parse(folder2.body()).as_object().at("id").as_string()};
        REQUIRE(send(s.port, http::verb::post, "/api/v1/vault/rekey", vid,
                     json::serialize(json::object{
                         {"salt", "1122"},
                         {"iterations", 600000},
                         {"check_blob", "new"},
                         {"recovery_salt", "44556677"},
                         {"recovery_blob", R"({"blob":"cjI=","iv":"cnI="})"},
                         {"items", json::array{json::object{
                                       {"id", item_id}, {"blob", "YmxvYjM="}, {"iv", "aXZ3"}}}},
                         {"folders",
                          json::array{json::object{{"id", folder2_id},
                                                   {"name_blob", "Rm9sZDI="},
                                                   {"name_iv", "ZnYy"}},
                                      json::object{{"id", "00000000-0000-0000-0000-000000000000"},
                                                   {"name_blob", "eA=="},
                                                   {"name_iv", "eXk="}}}}}))
                    .result_int() == 200);
        {
            const auto folders_after =
                json::parse(send(s.port, http::verb::get, "/api/v1/vault/folders", vid).body())
                    .as_array();
            REQUIRE(folders_after.size() == 1);
            CHECK(folders_after.at(0).as_object().at("id").as_string() == folder2_id);
            CHECK(folders_after.at(0).as_object().at("name_blob").as_string() == "Rm9sZDI=");
        }

        REQUIRE(send(s.port, http::verb::post, "/api/v1/vault/rekey", vid,
                     json::serialize(json::object{
                         {"salt", "1122"},
                         {"iterations", 600000},
                         {"check_blob", "new"},
                         {"recovery_salt", "44556677"},
                         {"recovery_blob", R"({"blob":"cjI=","iv":"cnI="})"},
                         {"items", json::array{json::object{
                                       {"id", item_id}, {"blob", "YmxvYjM="}, {"iv", "aXZ3"}}}}}))
                    .result_int() == 200);
        CHECK(json::parse(send(s.port, http::verb::get, "/api/v1/vault", vid).body())
                  .as_object()
                  .at("salt")
                  .as_string() == "1122");
        // The rekey rotated the recovery wrap to the fresh pair (a stale wrap
        // would point at a dead key).
        {
            const auto rotated =
                json::parse(send(s.port, http::verb::get, "/api/v1/vault", vid).body()).as_object();
            CHECK(rotated.at("recovery_salt").as_string() == "44556677");
            CHECK(rotated.at("recovery_blob").as_string() == R"({"blob":"cjI=","iv":"cnI="})");
        }
        // A rekey without recovery fields clears them rather than leaving a
        // wrap that no longer matches any live key.
        REQUIRE(send(s.port, http::verb::post, "/api/v1/vault/rekey", vid,
                     json::serialize(json::object{{"salt", "7788"},
                                                  {"iterations", 600000},
                                                  {"check_blob", "n2"},
                                                  {"items", json::array{}}}))
                    .result_int() == 200);
        CHECK(json::parse(send(s.port, http::verb::get, "/api/v1/vault", vid).body())
                  .as_object()
                  .at("recovery_salt")
                  .as_string()
                  .empty());
        // The KDF floor: a client asking for fewer iterations is clamped up
        // to the 600k default — no account can be talked into a cheap KDF.
        REQUIRE(send(s.port, http::verb::post, "/api/v1/vault/rekey", vid,
                     json::serialize(json::object{{"salt", "aabb"},
                                                  {"iterations", 100000},
                                                  {"check_blob", "n3"},
                                                  {"items", json::array{}}}))
                    .result_int() == 200);
        CHECK(json::parse(send(s.port, http::verb::get, "/api/v1/vault", vid).body())
                  .as_object()
                  .at("iterations")
                  .as_int64() == 600000);
        const auto rekeyed =
            json::parse(send(s.port, http::verb::get, "/api/v1/vault/items", vid).body())
                .as_array();
        REQUIRE(rekeyed.size() == 1);
        CHECK(rekeyed.at(0).as_object().at("blob").as_string() == "YmxvYjM=");

        REQUIRE(
            send(s.port, http::verb::delete_, "/api/v1/vault/items/" + item_id, vid).result_int() ==
            204);
        REQUIRE(send(s.port, http::verb::delete_, "/api/v1/vault", vid).result_int() == 204);
        CHECK(send(s.port, http::verb::get, "/api/v1/vault", vid).result_int() == 404);
    }

    SECTION("gallery: commit indexes exif and photo-meta serves it") {
        const auto created =
            send(s.port, http::verb::post, "/api/v1/spaces", token,
                 json::serialize(json::object{{"name", "Snaps"}, {"kind", "gallery"}}));
        REQUIRE(created.result_int() == 201);
        const std::string sid =
            std::string{json::parse(created.body()).as_object().at("id").as_string()};

        // Folders are plain dirs in the node tree.
        REQUIRE(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/nodes", token,
                     json::serialize(json::object{{"name", "2026"}, {"kind", "dir"}}))
                    .result_int() == 201);

        const std::vector<std::byte> photo = image_fixture::tiny_jpeg();
        const std::string nid = upload_file(s.port, token, sid, "gradient.jpg", photo);

        const auto meta =
            send(s.port, http::verb::get, "/api/v1/nodes/" + nid + "/photo-meta", token);
        REQUIRE(meta.result_int() == 200);
        const auto obj = json::parse(meta.body()).as_object();
        CHECK(obj.at("width").as_int64() == 64);
        CHECK(obj.at("height").as_int64() == 64);

        // EXIF-bearing uploads keep their capture data for the info panel.
        const std::vector<std::byte> exif =
            image_fixture::exif_jpeg("Testcam", "X-100", "2026:12:08 09:30:00", false, false);
        const std::string exif_id = upload_file(s.port, token, sid, "meta.jpg", exif);
        const auto exif_meta =
            send(s.port, http::verb::get, "/api/v1/nodes/" + exif_id + "/photo-meta", token);
        REQUIRE(exif_meta.result_int() == 200);
        const auto exif_obj = json::parse(exif_meta.body()).as_object();
        CHECK(exif_obj.at("taken_at").as_string() == "2026:12:08 09:30:00");
        CHECK(exif_obj.at("make").as_string() == "Testcam");

        // Thumbnails are served for gallery grids.
        const auto thumb =
            send(s.port, http::verb::get, "/api/v1/nodes/" + nid + "/thumb?size=256", token);
        CHECK(thumb.result_int() == 200);

        // A gallery space is still a node tree: files listing works.
        const auto children =
            send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/nodes?parent_id=root", token);
        REQUIRE(children.result_int() == 200);
        CHECK(json::parse(children.body()).as_array().size() == 3);
        // Listings carry the creation timestamp for sort UIs.
        CHECK(json::parse(children.body()).as_array().at(0).as_object().if_contains("created_at") !=
              nullptr);

        // include=media batches EXIF onto the listing for sort/group UIs.
        const auto with_media =
            send(s.port, http::verb::get,
                 "/api/v1/spaces/" + sid + "/nodes?parent_id=root&include=media", token);
        REQUIRE(with_media.result_int() == 200);
        const auto listed = json::parse(with_media.body()).as_array();
        REQUIRE(listed.size() == 3);
        for (const auto& item : listed) {
            const auto& entry = item.as_object();
            if (entry.at("name").as_string() == "gradient.jpg") {
                const auto& media = entry.at("media").as_object();
                CHECK(media.at("width").as_int64() == 64);
                CHECK(media.at("height").as_int64() == 64);
                CHECK(media.at("taken_at").is_string());
                CHECK((media.at("lat").is_double() || media.at("lat").is_null()));
            } else if (entry.at("name").as_string() == "meta.jpg") {
                const auto& media = entry.at("media").as_object();
                CHECK(media.at("taken_at").as_string() == "2026:12:08 09:30:00");
                CHECK(media.at("make").as_string() == "Testcam");
                CHECK(media.at("model").as_string() == "X-100");
            } else {
                // Folders never carry photo metadata.
                CHECK_FALSE(entry.if_contains("media") != nullptr);
            }
        }

        // Regression: request bodies past Beast's 1 MiB default request limit
        // must be accepted (the server configures a larger body_limit).
        std::vector<std::byte> big(1536 * 1024);
        for (std::size_t i = 0; i < big.size(); ++i) {
            big[i] = static_cast<std::byte>(i & 0xFF);
        }
        const std::string big_id = upload_file(s.port, token, sid, "big.bin", big);
        const auto big_meta = send(s.port, http::verb::get, "/api/v1/nodes/" + big_id, token);
        CHECK(big_meta.result_int() == 200);
    }

    SECTION("gallery: transform edits a photo as a new version") {
        const auto created =
            send(s.port, http::verb::post, "/api/v1/spaces", token,
                 json::serialize(json::object{{"name", "Edits"}, {"kind", "gallery"}}));
        REQUIRE(created.result_int() == 201);
        const std::string sid =
            std::string{json::parse(created.body()).as_object().at("id").as_string()};

        const std::string nid =
            upload_file(s.port, token, sid, "grad.jpg", image_fixture::rect_jpeg(32, 64));

        // A quarter turn lands as a new current version.
        const auto turned = send(s.port, http::verb::post, "/api/v1/nodes/" + nid + "/transform",
                                 token, json::serialize(json::object{{"rotate", 90}}));
        REQUIRE(turned.result_int() == 201);
        const auto turned_obj = json::parse(turned.body()).as_object();
        const std::string turned_version = std::string{turned_obj.at("version_id").as_string()};
        CHECK(turned_obj.at("node").as_object().at("current_version_id").as_string() ==
              turned_version);

        // The stored content really is the rotated image.
        const auto got = send(s.port, http::verb::get, "/api/v1/nodes/" + nid + "/content", token);
        REQUIRE(got.result_int() == 200);
        // ?download=1 forces a save in every engine: attachment disposition
        // carrying the node name, absent on the plain render request.
        const auto forced =
            send(s.port, http::verb::get, "/api/v1/nodes/" + nid + "/content?download=1", token);
        REQUIRE(forced.result_int() == 200);
        CHECK(std::string{forced.at(http::field::content_disposition)} ==
              "attachment; filename=\"grad.jpg\"");
        CHECK(std::none_of(got.begin(), got.end(), [](const auto& field) {
            return field.name() == http::field::content_disposition;
        }));
        int w = 0;
        int h = 0;
        int comp = 0;
        REQUIRE(stbi_info_from_memory(reinterpret_cast<const stbi_uc*>(got.body().data()),
                                      static_cast<int>(got.body().size()), &w, &h, &comp) != 0);
        CHECK(w == 64);
        CHECK(h == 32);

        // Cropping composes on top; the old versions are all retained.
        const auto cropped = send(
            s.port, http::verb::post, "/api/v1/nodes/" + nid + "/transform", token,
            json::serialize(json::object{
                {"rotate", 0}, {"crop", json::object{{"x", 0}, {"y", 0}, {"w", 16}, {"h", 16}}}}));
        REQUIRE(cropped.result_int() == 201);
        const auto small =
            send(s.port, http::verb::get, "/api/v1/nodes/" + nid + "/content", token);
        REQUIRE(small.result_int() == 200);
        REQUIRE(stbi_info_from_memory(reinterpret_cast<const stbi_uc*>(small.body().data()),
                                      static_cast<int>(small.body().size()), &w, &h, &comp) != 0);
        CHECK(w == 16);
        CHECK(h == 16);
        const auto versions =
            json::parse(
                send(s.port, http::verb::get, "/api/v1/nodes/" + nid + "/versions", token).body())
                .as_array();
        CHECK(versions.size() == 3);

        // Capture metadata outlives the edit: a re-encode carries no EXIF, so
        // the photo-meta row must keep taken_at/camera and only move dims.
        const auto exif_id =
            upload_file(s.port, token, sid, "meta.jpg",
                        image_fixture::exif_photo_jpeg(32, 64, "TestCam", "X-100",
                                                       "2026:12:08 09:30:00", false, false));
        const auto exif_turned =
            send(s.port, http::verb::post, "/api/v1/nodes/" + exif_id + "/transform", token,
                 json::serialize(json::object{{"rotate", 90}}));
        REQUIRE(exif_turned.result_int() == 201);
        const auto exif_meta =
            send(s.port, http::verb::get, "/api/v1/nodes/" + exif_id + "/photo-meta", token);
        REQUIRE(exif_meta.result_int() == 200);
        const auto exif_obj = json::parse(exif_meta.body()).as_object();
        CHECK(exif_obj.at("taken_at").as_string() == "2026:12:08 09:30:00");
        CHECK(exif_obj.at("make").as_string() == "TestCam");
        CHECK(exif_obj.at("width").as_int64() == 64);
        CHECK(exif_obj.at("height").as_int64() == 32);

        // PNG transforms keep the extension's format, and a sideways
        // orientation tag bakes upright without user rotation.
        const std::string png_id =
            upload_file(s.port, token, sid, "pic.png", image_fixture::tiny_png());
        const auto png_turned =
            send(s.port, http::verb::post, "/api/v1/nodes/" + png_id + "/transform", token,
                 json::serialize(json::object{{"rotate", 90}}));
        REQUIRE(png_turned.result_int() == 201);
        const auto png_got =
            send(s.port, http::verb::get, "/api/v1/nodes/" + png_id + "/content", token);
        REQUIRE(png_got.result_int() == 200);
        const auto png_bytes = png_got.body();
        CHECK(png_bytes.size() >= 8);
        CHECK(png_bytes.substr(0, 4) == std::string{"\x89PNG", 4});
        REQUIRE(stbi_info_from_memory(reinterpret_cast<const stbi_uc*>(png_bytes.data()),
                                      static_cast<int>(png_bytes.size()), &w, &h, &comp) != 0);
        CHECK(w == 16);
        CHECK(h == 32);

        const std::string side_id =
            upload_file(s.port, token, sid, "side.jpg", image_fixture::oriented_jpeg(32, 64, 6));
        const auto side_turned =
            send(s.port, http::verb::post, "/api/v1/nodes/" + side_id + "/transform", token,
                 json::serialize(json::object{{"rotate", 0}}));
        REQUIRE(side_turned.result_int() == 201);
        const auto side_got =
            send(s.port, http::verb::get, "/api/v1/nodes/" + side_id + "/content", token);
        REQUIRE(side_got.result_int() == 200);
        REQUIRE(stbi_info_from_memory(reinterpret_cast<const stbi_uc*>(side_got.body().data()),
                                      static_cast<int>(side_got.body().size()), &w, &h,
                                      &comp) != 0);
        CHECK(w == 64);
        CHECK(h == 32);

        // WebP rotates through the same route and keeps its format; stb
        // cannot read the result, so dimensions come from libwebp.
        const std::string webp_id =
            upload_file(s.port, token, sid, "shot.webp", image_fixture::lossless_webp(32, 64));
        const auto webp_turned =
            send(s.port, http::verb::post, "/api/v1/nodes/" + webp_id + "/transform", token,
                 json::serialize(json::object{{"rotate", 90}}));
        REQUIRE(webp_turned.result_int() == 201);
        const auto webp_got =
            send(s.port, http::verb::get, "/api/v1/nodes/" + webp_id + "/content", token);
        REQUIRE(webp_got.result_int() == 200);
        const std::string webp_bytes = webp_got.body();
        CHECK(webp_bytes.substr(0, 4) == "RIFF");
        CHECK(webp_bytes.substr(8, 4) == "WEBP");
        CHECK(webp_bytes.substr(12, 4) == "VP8L");
        int ww = 0;
        int wh = 0;
        REQUIRE(WebPGetInfo(reinterpret_cast<const uint8_t*>(webp_bytes.data()), webp_bytes.size(),
                            &ww, &wh) != 0);
        CHECK(ww == 64);
        CHECK(wh == 32);

        // Capture data from a webp EXIF chunk lands in photo-meta at commit
        // and only the dimensions move on edit — same contract as JPEG.
        const std::string webp_meta_id =
            upload_file(s.port, token, sid, "meta.webp",
                        image_fixture::exif_webp(image_fixture::lossless_webp(32, 64), "TestCam",
                                                 "X-100", "2026:12:08 09:30:00", 6));
        const auto webp_meta_turned =
            send(s.port, http::verb::post, "/api/v1/nodes/" + webp_meta_id + "/transform", token,
                 json::serialize(json::object{{"rotate", 0}}));
        REQUIRE(webp_meta_turned.result_int() == 201);
        const auto webp_meta =
            send(s.port, http::verb::get, "/api/v1/nodes/" + webp_meta_id + "/photo-meta", token);
        REQUIRE(webp_meta.result_int() == 200);
        const auto webp_meta_obj = json::parse(webp_meta.body()).as_object();
        CHECK(webp_meta_obj.at("taken_at").as_string() == "2026:12:08 09:30:00");
        CHECK(webp_meta_obj.at("make").as_string() == "TestCam");
        CHECK(webp_meta_obj.at("width").as_int64() == 64);
        CHECK(webp_meta_obj.at("height").as_int64() == 32);

        // Rejects: bad rotate value, out-of-bounds crop, directories,
        // non-image files, trashed nodes and read-only grants.
        CHECK(send(s.port, http::verb::post, "/api/v1/nodes/" + nid + "/transform", token,
                   json::serialize(json::object{{"rotate", 45}}))
                  .result_int() == 400);
        CHECK(send(s.port, http::verb::post, "/api/v1/nodes/" + nid + "/transform", token,
                   json::serialize(json::object{
                       {"rotate", 0},
                       {"crop", json::object{{"x", -1}, {"y", 0}, {"w", 8}, {"h", 8}}}}))
                  .result_int() == 400);
        const auto folder =
            send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/nodes", token,
                 json::serialize(json::object{{"name", "f"}, {"kind", "dir"}}));
        REQUIRE(folder.result_int() == 201);
        const std::string dir_id =
            std::string{json::parse(folder.body()).as_object().at("id").as_string()};
        CHECK(send(s.port, http::verb::post, "/api/v1/nodes/" + dir_id + "/transform", token,
                   json::serialize(json::object{{"rotate", 90}}))
                  .result_int() == 400);
        const std::string bin_id =
            upload_file(s.port, token, sid, "blob.bin", std::vector<std::byte>(128, std::byte{0}));
        CHECK(send(s.port, http::verb::post, "/api/v1/nodes/" + bin_id + "/transform", token,
                   json::serialize(json::object{{"rotate", 90}}))
                  .result_int() == 415);
        REQUIRE(send(s.port, http::verb::delete_, "/api/v1/nodes/" + nid, token).result_int() ==
                204);
        CHECK(send(s.port, http::verb::post, "/api/v1/nodes/" + nid + "/transform", token,
                   json::serialize(json::object{{"rotate", 90}}))
                  .result_int() == 409);

        REQUIRE(
            send(s.port, http::verb::post, "/api/v1/auth/register", "",
                 json::serialize(json::object{{"username", "gil"}, {"password", "native pass 3"}}))
                .result_int() == 201);
        const std::string gil = login_token(s.port, "gil", "native pass 3");
        REQUIRE(!gil.empty());
        REQUIRE(send(s.port, http::verb::post, "/api/v1/grants", token,
                     json::serialize(json::object{{"space_id", sid},
                                                  {"principal_type", "user"},
                                                  {"principal", "gil"},
                                                  {"role", "viewer"}}))
                    .result_int() == 201);
        CHECK(send(s.port, http::verb::post, "/api/v1/nodes/" + exif_id + "/transform", gil,
                   json::serialize(json::object{{"rotate", 90}}))
                  .result_int() == 403);

        // Orphaned thumbnails die with their version: view the thumb, purge
        // the node, run the retention sweep — the row must be gone.
        REQUIRE(send(s.port, http::verb::get, "/api/v1/nodes/" + exif_id + "/thumb?size=256", token)
                    .result_int() == 200);
        auto thumbs = ether::test::run(pool.query("SELECT count(*)::text FROM photo_thumbnails"));
        REQUIRE(std::stoll(*thumbs.rows[0].cells[0]) == 1);
        REQUIRE(send(s.port, http::verb::delete_, "/api/v1/nodes/" + exif_id, token).result_int() ==
                204);
        REQUIRE(send(s.port, http::verb::delete_, "/api/v1/nodes/" + exif_id + "?purge=1", token)
                    .result_int() == 204);
        ether::test::run(ether::sync::enforce_retention_all(pool, s.storage));
        thumbs = ether::test::run(pool.query("SELECT count(*)::text FROM photo_thumbnails"));
        CHECK(*thumbs.rows[0].cells[0] == "0");
    }

    SECTION("contacts: cards, account links and search") {
        const auto created =
            send(s.port, http::verb::post, "/api/v1/spaces", token,
                 json::serialize(json::object{{"name", "Folks"}, {"kind", "contacts"}}));
        REQUIRE(created.result_int() == 201);
        const std::string sid =
            std::string{json::parse(created.body()).as_object().at("id").as_string()};

        // Minimal: just a name.
        const auto minimal = send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/contacts",
                                  token, json::serialize(json::object{{"name", "Zoe Azure"}}));
        REQUIRE(minimal.result_int() == 201);
        const auto minimal_obj = json::parse(minimal.body()).as_object();
        CHECK(minimal_obj.at("name").as_string() == "Zoe Azure");
        CHECK(minimal_obj.at("linked").is_null());
        CHECK(minimal_obj.at("can_edit").as_bool() == true);

        // Full card with emails and phones.
        const auto full =
            send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/contacts", token,
                 json::serialize(
                     json::object{{"name", "Bob Castor"},
                                  {"organization", "Castor Baking"},
                                  {"emails", json::array{"bob@castor.example", "b@c.example"}},
                                  {"phones", json::array{"+1 555 0100"}},
                                  {"address", "12 Flour St"},
                                  {"birthday", "May 5"},
                                  {"notes", "prefers email"}}));
        REQUIRE(full.result_int() == 201);
        const auto full_obj = json::parse(full.body()).as_object();
        const std::string full_id = std::string{full_obj.at("id").as_string()};
        const auto& emails = full_obj.at("emails").as_array();
        REQUIRE(emails.size() == 2);
        CHECK(emails.at(0).as_string() == "bob@castor.example");

        // Listing sorts by name; q filters across name/organization/emails.
        const auto listed =
            json::parse(
                send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/contacts", token).body())
                .as_array();
        REQUIRE(listed.size() == 2);
        CHECK(listed.at(0).as_object().at("name").as_string() == "Bob Castor");
        const auto found = json::parse(
            send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/contacts?q=castor", token)
                .body());
        CHECK(found.as_array().size() == 1);
        CHECK(found.as_array().at(0).as_object().at("id").as_string() == full_id);

        // The creator's own account links up and reports the bare username.
        const auto me =
            json::parse(send(s.port, http::verb::get, "/api/v1/me", token).body()).as_object();
        const std::string my_id = std::string{me.at("id").as_string()};
        const auto linked =
            send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/contacts", token,
                 json::serialize(json::object{{"name", "Ana Link"}, {"linked_user_id", my_id}}));
        REQUIRE(linked.result_int() == 201);
        const auto linked_obj = json::parse(linked.body()).as_object();
        CHECK(linked_obj.at("linked").as_object().at("handle").as_string() == "ana");
        CHECK(linked_obj.at("linked").as_object().at("presence").is_string());

        // An unknown account id is rejected; unlinking survives.
        CHECK(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/contacts", token,
                   json::serialize(
                       json::object{{"name", "Ghost"},
                                    {"linked_user_id", "00000000-0000-0000-0000-000000000000"}}))
                  .result_int() == 400);
        const auto unlinked = send(s.port, http::verb::put,
                                   "/api/v1/spaces/" + sid + "/contacts/" +
                                       std::string{linked_obj.at("id").as_string()},
                                   token, json::serialize(json::object{{"name", "Ana Link"}}));
        REQUIRE(unlinked.result_int() == 200);
        CHECK(json::parse(unlinked.body()).as_object().at("linked").is_null());

        // Editor rights: full edit and delete; viewer grants only read.
        const auto updated =
            send(s.port, http::verb::put, "/api/v1/spaces/" + sid + "/contacts/" + full_id, token,
                 json::serialize(json::object{{"name", "Bob Castor II"},
                                              {"emails", json::array{"bob2@castor.example"}}}));
        REQUIRE(updated.result_int() == 200);
        CHECK(json::parse(updated.body()).as_object().at("name").as_string() == "Bob Castor II");
        REQUIRE(
            send(s.port, http::verb::post, "/api/v1/auth/register", "",
                 json::serialize(json::object{{"username", "gil"}, {"password", "native pass 3"}}))
                .result_int() == 201);
        const std::string gil = login_token(s.port, "gil", "native pass 3");
        REQUIRE(!gil.empty());
        REQUIRE(send(s.port, http::verb::post, "/api/v1/grants", token,
                     json::serialize(json::object{{"space_id", sid},
                                                  {"principal_type", "user"},
                                                  {"principal", "gil"},
                                                  {"role", "viewer"}}))
                    .result_int() == 201);
        CHECK(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/contacts", gil,
                   json::serialize(json::object{{"name", "Nope"}}))
                  .result_int() == 403);
        CHECK(send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/contacts/" + full_id, gil)
                  .result_int() == 200);
        REQUIRE(send(s.port, http::verb::delete_, "/api/v1/spaces/" + sid + "/contacts/" + full_id,
                     token)
                    .result_int() == 204);
        CHECK(send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/contacts/" + full_id, token)
                  .result_int() == 404);
    }
}

TEST_CASE("user backup archives and restores an account") {
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.migrate(db::embedded_migrations()));
    ether::test::run(pool.exec("TRUNCATE chunks, users, spaces, nodes, versions, journal, "
                               "chunk_refs, shares, grants, groups, group_members, "
                               "board_posts, photo_meta, photo_thumbnails, audit_log, "
                               "wopi_tokens, wopi_locks, settings, conversations, "
                               "conversation_members, messages, chat_identities, "
                               "conversation_keys, vaults, vault_items CASCADE"));
    temp_dir store{"ether-native-backup-"};
    native_stack s{pool, store.path};

    REQUIRE(
        send(s.port, http::verb::post, "/api/v1/auth/register", "",
             json::serialize(json::object{{"username", "backup"}, {"password", "backup pass 1"}}))
            .result_int() == 201);
    const std::string token = login_token(s.port, "backup", "backup pass 1");
    REQUIRE(!token.empty());

    // A files space with nested content plus a vault (sealed export).
    const std::string sid = std::string{
        json::parse(send(s.port, http::verb::post, "/api/v1/spaces", token,
                         json::serialize(json::object{{"name", "Home"}, {"kind", "files"}}))
                        .body())
            .as_object()
            .at("id")
            .as_string()};
    const std::vector<std::byte> payload(300'000, std::byte{0x5a});
    upload_file(s.port, token, sid, "journal.bin", payload);
    const auto folder = send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/nodes", token,
                             json::serialize(json::object{{"name", "Archive"}, {"kind", "dir"}}));
    REQUIRE(folder.result_int() == 201);
    const std::string folder_id =
        std::string{json::parse(folder.body()).as_object().at("id").as_string()};
    const std::string note_id =
        upload_file(s.port, token, sid, "note.txt", {{std::byte{'h'}, std::byte{'i'}}});
    REQUIRE(send(s.port, http::verb::patch, "/api/v1/nodes/" + note_id, token,
                 json::serialize(json::object{{"parent_id", folder_id}}))
                .result_int() == 200);
    REQUIRE(send(s.port, http::verb::post, "/api/v1/vault", token,
                 json::serialize(json::object{
                     {"salt", "abcdef02"},
                     {"iterations", 600000},
                     {"check_blob", "iv:ct"},
                 }))
                .result_int() == 201);

    // Download the archive; the streamed zip must contain the manifest, the
    // file tree, and the sealed vault blob.
    const auto archive_res = send(s.port, http::verb::get, "/api/v1/me/backup", token);
    REQUIRE(archive_res.result_int() == 200);
    CHECK(archive_res.find(http::field::content_type)->value() == "application/zip");
    const std::string archive_text = archive_res.body();
    REQUIRE(archive_text.size() > payload.size());

    namespace ezio = boost::asio;
    const std::span<const std::byte> archive{
        reinterpret_cast<const std::byte*>(archive_text.data()), archive_text.size()};
    auto parsed = ether::test::run(ether::sync::zip::reader::parse(
        [archive](std::uint64_t offset,
                  std::uint32_t length) -> ezio::awaitable<std::vector<std::byte>> {
            co_return std::vector<std::byte>{archive.begin() + static_cast<long>(offset),
                                             archive.begin() + static_cast<long>(offset + length)};
        },
        archive.size()));
    REQUIRE(parsed.has_value());
    bool has_manifest = false;
    bool has_journal = false;
    bool has_note = false;
    bool has_vault = false;
    for (const auto& e : parsed->entries()) {
        has_manifest = has_manifest || e.name == "manifest.json";
        has_journal = has_journal || e.name.find("journal.bin") != std::string::npos;
        has_note = has_note || e.name.find("Archive/note.txt") != std::string::npos;
        has_vault = has_vault || e.name == "sealed/vault.json";
    }
    CHECK(has_manifest);
    CHECK(has_journal);
    CHECK(has_note);
    CHECK(has_vault);

    // Round-trip: upload the archive back as a chunk and restore it.
    body_request chunk_req{http::verb::post, "/api/v1/chunks", 11};
    chunk_req.set(http::field::authorization, "Bearer " + token);
    chunk_req.body() = archive_text;
    chunk_req.prepare_payload();
    net::io_context chunk_io;
    beast::tcp_stream chunk_stream{chunk_io};
    chunk_stream.connect(net::ip::tcp::resolver{chunk_io}.resolve("127.0.0.1", s.port));
    http::write(chunk_stream, chunk_req);
    beast::flat_buffer chunk_buffer;
    body_response chunk_res;
    http::read(chunk_stream, chunk_buffer, chunk_res);
    boost::system::error_code chunk_ec;
    chunk_stream.socket().shutdown(net::ip::tcp::socket::shutdown_both, chunk_ec);
    REQUIRE(chunk_res.result_int() == 200);
    const std::string archive_hash =
        std::string{json::parse(chunk_res.body()).as_object().at("hash").as_string()};

    const auto restore_res =
        send(s.port, http::verb::post, "/api/v1/me/backup/restore", token,
             json::serialize(json::object{
                 {"size", static_cast<std::int64_t>(archive_text.size())},
                 {"chunks",
                  json::array{json::object{{"hash", archive_hash},
                                           {"size", static_cast<std::int64_t>(archive_text.size())},
                                           {"offset", 0}}}}}));
    REQUIRE(restore_res.result_int() == 201);
    const auto summary = json::parse(restore_res.body()).as_object();
    CHECK(summary.at("created").as_array().size() >= 2); // Home + account data

    // The restored Home space carries the same file tree and bytes.
    const auto spaces =
        json::parse(send(s.port, http::verb::get, "/api/v1/spaces", token).body()).as_array();
    std::string restored_id;
    for (const auto& sp : spaces) {
        if (std::string_view{sp.as_object().at("name").as_string()}.starts_with("Restored Home")) {
            restored_id = std::string{sp.as_object().at("id").as_string()};
        }
    }
    REQUIRE(!restored_id.empty());
    const auto root =
        json::parse(send(s.port, http::verb::get,
                         "/api/v1/spaces/" + restored_id + "/nodes?parent_id=root", token)
                        .body())
            .as_array();
    REQUIRE(root.size() == 2);
    for (const auto& node : root) {
        if (std::string_view{node.as_object().at("name").as_string()} == "journal.bin") {
            CHECK(node.as_object().at("size").as_int64() == 300'000);
        }
    }

    // A restore manifest that lies about a chunk's size must be rejected
    // before any read: span sizes index into the stored chunk buffer.
    const auto mismatch = send(
        s.port, http::verb::post, "/api/v1/me/backup/restore", token,
        json::serialize(json::object{
            {"size", static_cast<std::int64_t>(archive_text.size()) + 1},
            {"chunks",
             json::array{json::object{{"hash", archive_hash},
                                      {"size", static_cast<std::int64_t>(archive_text.size()) + 1},
                                      {"offset", 0}}}}}));
    CHECK(mismatch.result_int() == 400);
}
