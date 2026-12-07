#pragma once

#include <boost/asio.hpp>
#include <catch2/catch_test_macros.hpp>
#include <cstdlib>
#include <optional>
#include <string>

#include <ether/db/pool.hpp>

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

} // namespace ether::test
