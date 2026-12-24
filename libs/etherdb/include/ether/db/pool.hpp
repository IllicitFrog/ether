#pragma once

#include <boost/asio/awaitable.hpp>
#include <boost/asio/thread_pool.hpp>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <ether/db/migrations.hpp>

namespace ether::db {

namespace net = boost::asio;

// One result row: positional cells; nullopt cell = SQL NULL.
struct row {
    std::vector<std::optional<std::string>> cells;
};

struct result {
    std::vector<row> rows;
    std::uint64_t affected{0};
};

// PostgreSQL error; sqlstate carries the SQLSTATE (e.g. "23505" unique
// violation) so callers can react to specific conditions.
class error : public std::runtime_error {
  public:
    error(std::string message, std::string sqlstate = std::string());
    [[nodiscard]] const std::string& sqlstate() const noexcept { return sqlstate_; }

  private:
    std::string sqlstate_;
};

namespace detail {
struct pool_conn;
struct pool_impl;
} // namespace detail

// Queries inside a with_transaction block. Runs on the transaction's
// dedicated connection; do not use pool::query inside a transaction.
class session {
  public:
    net::awaitable<result> query(std::string_view sql,
                                 std::vector<std::optional<std::string>> params = {});
    net::awaitable<result> exec(std::string_view sql);

  private:
    friend class pool;
    explicit session(detail::pool_conn& conn);
    detail::pool_conn& conn_;
};

// Fixed-size libpq connection pool. Queries run on an internal thread pool
// (libpq is synchronous); callers co_await from any executor.
class pool {
  public:
    // Opens all connections synchronously; throws db::error on failure.
    // synchronous_commit=false puts every session in SET synchronous_commit
    // TO OFF (re-applied after each reconnect): commits stop waiting for the
    // WAL fsync, trading the last ~write_flush window of durability on an OS
    // crash for throughput on fsync-bound disks.
    pool(std::string dsn, unsigned connections, bool synchronous_commit = true);
    ~pool();

    pool(pool&&) noexcept;
    pool& operator=(pool&&) noexcept;
    pool(const pool&) = delete;
    pool& operator=(const pool&) = delete;

    // Parameterized query ($1..$n, text format). nullopt param = SQL NULL.
    net::awaitable<result> query(std::string_view sql,
                                 std::vector<std::optional<std::string>> params = {});

    // Unparameterized execution; multi-statement SQL allowed (migrations).
    net::awaitable<result> exec(std::string_view sql);

    // Runs fn inside BEGIN/COMMIT on one pinned connection; ROLLBACK on any
    // exception. Use the passed session for statements.
    net::awaitable<void> with_transaction(const std::function<net::awaitable<void>(session&)>& fn);

    // Applies pending migrations in order on one connection, each in its own
    // transaction; safe to call on every boot.
    net::awaitable<void> migrate(std::span<const migration> migrations);

    // Executor of the internal blocking worker threads. CPU-heavy work
    // (argon2 hash/verify) must co_spawn here — a hash on the io thread
    // stalls every open connection for its full duration.
    [[nodiscard]] net::thread_pool::executor_type worker_executor() const noexcept;

    [[nodiscard]] const std::string& dsn() const noexcept;

  private:
    std::unique_ptr<detail::pool_impl> impl_;
};

} // namespace ether::db
