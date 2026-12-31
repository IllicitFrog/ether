#pragma once

#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>

#include <ether/db/pool.hpp>
#include <ether/store/store.hpp>

namespace ether::test {

namespace net = boost::asio;

// Drive an awaitable to completion on a private io_context.
template <typename T> T run(net::awaitable<T> work) {
    net::io_context io;
    auto future = net::co_spawn(io, std::move(work), net::use_future);
    io.run();
    return future.get();
}

// Test database from ETHER_TEST_DSN, else the default local dev socket.
// Skips the test (instead of failing) when no database is reachable.
inline db::pool make_pool_or_skip() {
    const char* env = std::getenv("ETHER_TEST_DSN");
    const std::string dsn =
        (env != nullptr && *env != '\0') ? env : "host=/run/postgresql dbname=ether_test";
    try {
        return db::pool{dsn, 2};
    } catch (const std::exception&) {
        SKIP("postgres test database unavailable (tried: " << dsn << ")");
    }
}

// Store parameters for fixtures on the shared test database. Each case opens
// its own throwaway store while `chunks` keeps the rows of earlier cases, so
// the checks in store::open() — which the server never skips — are off here.
inline store::storage_params fixture_storage(std::filesystem::path root) {
    store::storage_params params;
    params.root = std::move(root);
    params.chunking = {64 * 1024, 128 * 1024, 512 * 1024};
    params.shared_database = true;
    return params;
}

namespace http = boost::beast::http;
namespace beast = boost::beast;

using body_request = http::request<http::string_body>;
using body_response = http::response<http::string_body>;

// Ephemeral directory (removed on scope exit) for on-disk fixtures.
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

inline body_response send(const std::string& port, http::verb method, std::string target,
                          const std::string& token = {}, std::string body = {},
                          const std::string& content_type = {}) {
    body_request req{method, std::move(target), 11};
    if (!token.empty()) {
        req.set(http::field::authorization, "Bearer " + token);
    }
    if (!body.empty()) {
        req.set(http::field::content_type,
                content_type.empty() ? std::string{"application/json"} : content_type);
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

} // namespace ether::test
