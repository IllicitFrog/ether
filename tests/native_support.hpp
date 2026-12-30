#pragma once

// Native-stack harness shared by the per-area spaces e2e tests (the split-up
// successor of the monolithic spaces_native_e2e_test.cpp): an in-process
// ether::http::server with the api/sync/wopi/ws routes on 127.0.0.1:0,
// request helpers, bundle zip fixtures and the per-test environment.

#include <boost/asio.hpp>
#include <boost/beast.hpp>
#include <boost/json.hpp>
#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <map>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>
#include <zlib.h>

#include <ether/api/api.hpp>
#include <ether/db/migrations.hpp>
#include <ether/db/pool.hpp>
#include <ether/http/server.hpp>
#include <ether/store/store.hpp>
#include <ether/sync/notifier.hpp>
#include <ether/sync/repo.hpp>
#include <ether/sync/routes.hpp>
#include <ether/sync/zip.hpp>

#include "support.hpp"

namespace ether::test {

namespace db = ether::db;
namespace json = boost::json;
namespace zip = ether::sync::zip;

struct native_stack {
    ether::http::registry metrics;
    ether::http::router api;
    ether::http::ws_hub hub;
    // One-time ws tickets: tests connect call-capable sockets by trading a
    // ticket with {"calls": true}.
    std::shared_ptr<etherd::ws_tickets> tickets = std::make_shared<etherd::ws_tickets>();
    // Pumps pg_notify into the hub: without it, ws-targeted pushes (chat
    // pings, call signaling) never reach the sockets.
    ether::sync::notifier journal_notifier;
    ether::store::store storage;
    net::io_context io;
    std::unique_ptr<ether::http::server> server;
    std::thread runner;
    std::string port;

    native_stack(db::pool& pool, const std::filesystem::path& store_root)
        : journal_notifier(pool.dsn(), hub),
          storage(ether::store::storage_params{.root = store_root,
                                               .zstd_level = 3,
                                               .encryption = true,
                                               .chunking = {64 * 1024, 128 * 1024, 512 * 1024}},
                  pool) {
        ether::test::run(storage.open());
        etherd::wire_api_routes(api, pool, {.time_cost = 1, .memory_kib = 8192, .parallelism = 1},
                                {}, tickets);
        ether::sync::wire_sync_routes(api, pool, storage, nullptr, &hub);
        ether::sync::wire_dr_routes(api, pool, storage);
        ether::sync::wire_wopi_routes(api, pool, storage, "", "", "");
        ether::http::ws_config events_ws = ether::sync::make_ws_config(
            pool, &hub, [tickets = this->tickets](const std::string& ticket) {
                return tickets->consume(ticket);
            });
        const std::vector<std::pair<std::string, std::size_t>> body_caps = {
            {"/attachments", 16 * 1024 * 1024}};
        server = std::make_unique<ether::http::server>(
            io, ether::http::server::endpoint{"127.0.0.1", 0}, api, metrics, std::nullopt, &hub,
            &events_ws, 9 * 1024 * 1024, nullptr, body_caps);
        port = std::to_string(server->port());
        server->start();
        journal_notifier.start();
        runner = std::thread{[this] { io.run(); }};
    }

    ~native_stack() {
        // The runner stops FIRST: DR's restore/apply schedules a delayed
        // std::exit(42) on the io thread (the deliberate restart), and the
        // notifier's up-to-a-second join must not open a window for it.
        server->stop();
        io.stop();
        if (runner.joinable()) {
            runner.join();
        }
        journal_notifier.stop(); // before the hub it publishes into
    }
};

// Like send(), but with an explicit content type (binary uploads).
inline body_response send_raw(const std::string& port, http::verb method, std::string target,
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
inline body_response send_with_headers(const std::string& port, http::verb method,
                                       std::string target,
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

inline std::string login_token(const std::string& port, const std::string& username,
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
inline std::string upload_file(const std::string& port, const std::string& token,
                               const std::string& sid, const std::string& name,
                               const std::vector<std::byte>& bytes) {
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
inline std::string make_zip(const std::vector<std::pair<std::string, std::string>>& entries) {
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
inline std::string
make_zip_mixed(const std::vector<std::pair<std::string, std::string>>& stored,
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

// One TEST_CASE's worth of native-stack environment: a live-or-skip pool,
// migrations + the standard table reset, a temp store, the booted stack and
// a registered user "ana" with a login token.
struct native_env {
    db::pool pool;
    temp_dir store;
    native_stack stack;
    std::string token;

    native_env() : pool{make_pool_or_skip()}, store{"ether-native-"}, stack{pool, store.path} {
        run(pool.migrate(db::embedded_migrations()));
        run(pool.exec("TRUNCATE chunks, users, spaces, nodes, versions, journal, "
                      "chunk_refs, shares, grants, groups, group_members, "
                      "board_posts, photo_meta, photo_thumbnails, audit_log, "
                      "contacts, wopi_tokens, wopi_locks, settings CASCADE"));
        run(pool.exec(
            "INSERT INTO settings (key, value) VALUES ('space_grace_days', '30'::jsonb)"));
        REQUIRE(
            send(stack.port, http::verb::post, "/api/v1/auth/register", "",
                 json::serialize(json::object{{"username", "ana"}, {"password", "native pass 1"}}))
                .result_int() == 201);
        token = login_token(stack.port, "ana", "native pass 1");
        REQUIRE(!token.empty());
    }
};

} // namespace ether::test
