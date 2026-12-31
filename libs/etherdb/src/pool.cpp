#include "ether/db/pool.hpp"

#include <algorithm>
#include <atomic>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <condition_variable>
#include <cstdlib>
#include <format>
#include <libpq-fe.h>
#include <mutex>

namespace ether::db {

namespace net = boost::asio;

namespace detail {

struct pool_conn {
    PGconn* pg{nullptr};
    std::mutex mu;
    bool busy{false};
    bool session_ready{false}; // session pragma applied to the live socket
    bool synchronous_commit_off{false};
    // Set when a conn is released with a possibly-open transaction (a
    // cancelled with_transaction): ensure_connected then PQresets the session.
    bool needs_reset{false};
};

struct pool_impl {
    explicit pool_impl(unsigned connections, std::string connection_dsn)
        : workers(connections), dsn(std::move(connection_dsn)) {
        conns.reserve(connections);
    }
    ~pool_impl() {
        // In-flight jobs legally use the conns until they finish: join the
        // workers before PQfinish, or member destruction frees in-use PGconns.
        workers.join();
        for (auto& conn : conns) {
            if (conn->pg != nullptr) {
                PQfinish(conn->pg);
            }
        }
    }

    pool_conn& acquire() {
        std::unique_lock lock{checkout_mu};
        checkout_cv.wait(lock, [this] {
            return std::any_of(conns.begin(), conns.end(),
                               [](const std::unique_ptr<pool_conn>& c) { return !c->busy; });
        });
        for (auto& conn : conns) {
            if (!conn->busy) {
                conn->busy = true;
                return *conn;
            }
        }
        throw error{"pool invariant violated: no free connection after wait"};
    }

    void release(pool_conn& conn) {
        {
            const std::lock_guard lock{checkout_mu};
            conn.busy = false;
        }
        // Exactly one connection was freed; one waiter can proceed.
        checkout_cv.notify_one();
    }

    net::thread_pool workers;
    std::string dsn;
    std::vector<std::unique_ptr<pool_conn>> conns;
    std::mutex checkout_mu;
    std::condition_variable checkout_cv;
};

} // namespace detail

error::error(std::string message, std::string sqlstate)
    : std::runtime_error(std::move(message)), sqlstate_(std::move(sqlstate)) {}

namespace {

[[noreturn]] void fail(PGresult* res, PGconn* conn) {
    const std::string message = conn != nullptr ? PQerrorMessage(conn) : "postgres error";
    std::string state;
    if (res != nullptr) {
        const char* raw = PQresultErrorField(res, PG_DIAG_SQLSTATE);
        if (raw != nullptr) {
            state = raw; // copy before PQclear frees the result this points into
        }
        PQclear(res);
    }
    throw error{std::format("query failed: {}", message), std::move(state)};
}

result collect(PGresult* res) {
    result out;
    if (PQresultStatus(res) == PGRES_TUPLES_OK) {
        const int rows = PQntuples(res);
        const int fields = PQnfields(res);
        out.rows.reserve(static_cast<std::size_t>(rows));
        for (int r = 0; r < rows; ++r) {
            db::row row_value;
            row_value.cells.reserve(static_cast<std::size_t>(fields));
            for (int f = 0; f < fields; ++f) {
                if (PQgetisnull(res, r, f) == 1) {
                    row_value.cells.emplace_back(std::nullopt);
                } else {
                    row_value.cells.emplace_back(std::string{PQgetvalue(res, r, f)});
                }
            }
            out.rows.push_back(std::move(row_value));
        }
    } else {
        const char* affected = PQcmdTuples(res);
        if (affected != nullptr && *affected != '\0') {
            out.affected = std::strtoull(affected, nullptr, 10);
        }
    }
    PQclear(res);
    return out;
}

// A dropped or server-restarted connection must heal itself: libpq will not
// reconnect on its own, and a pool full of dead sockets means every query
// fails until the process restarts. Cheap no-op while healthy. The session
// pragma rides along here, not only at open: PQreset yields a fresh session
// with server defaults, so every reconnect re-applies it.
void exec_sql(PGconn* pg, const std::string& sql);

void ensure_connected(detail::pool_conn& conn) {
    // A cancelled with_transaction hands the conn back mid-transaction: PQreset
    // also clears any open BEGIN server-side, so the next borrower starts clean.
    if (conn.needs_reset) {
        conn.needs_reset = false;
        conn.session_ready = false;
        PQreset(conn.pg);
        if (PQstatus(conn.pg) != CONNECTION_OK) {
            fail(nullptr, conn.pg);
        }
    }
    if (PQstatus(conn.pg) == CONNECTION_OK && conn.session_ready) {
        return;
    }
    if (PQstatus(conn.pg) != CONNECTION_OK) {
        PQreset(conn.pg);
        if (PQstatus(conn.pg) != CONNECTION_OK) {
            fail(nullptr, conn.pg);
        }
        conn.session_ready = false;
    }
    if (!conn.session_ready) {
        if (conn.synchronous_commit_off) {
            exec_sql(conn.pg, "SET synchronous_commit TO OFF");
        }
        // One wedged query must not hold a conn forever; 5 min is generous even
        // for gc-sized aggregates, and short statements never come near it.
        exec_sql(conn.pg, "SET statement_timeout TO '5min'");
        conn.session_ready = true;
    }
}

result exec_params_blocking(detail::pool_conn& conn, const std::string& sql,
                            const std::vector<std::optional<std::string>>& params) {
    const std::lock_guard lock{conn.mu};
    ensure_connected(conn);
    std::vector<const char*> argv;
    argv.reserve(params.size());
    for (const auto& param : params) {
        argv.push_back(param.has_value() ? param->c_str() : nullptr);
    }
    PGresult* res = PQexecParams(conn.pg, sql.c_str(), static_cast<int>(params.size()), nullptr,
                                 argv.empty() ? nullptr : argv.data(), nullptr, nullptr, 0);
    if (res == nullptr) {
        fail(nullptr, conn.pg);
    }
    const ExecStatusType status = PQresultStatus(res);
    if (status == PGRES_TUPLES_OK || status == PGRES_COMMAND_OK) {
        return collect(res);
    }
    fail(res, conn.pg);
}

result exec_plain_blocking(detail::pool_conn& conn, const std::string& sql) {
    const std::lock_guard lock{conn.mu};
    ensure_connected(conn);
    PGresult* res = PQexec(conn.pg, sql.c_str());
    if (res == nullptr) {
        fail(nullptr, conn.pg);
    }
    const ExecStatusType status = PQresultStatus(res);
    if (status == PGRES_TUPLES_OK || status == PGRES_COMMAND_OK) {
        return collect(res);
    }
    fail(res, conn.pg);
}

void exec_sql(PGconn* pg, const std::string& sql) {
    PGresult* res = PQexec(pg, sql.c_str());
    if (res == nullptr) {
        fail(nullptr, pg);
    }
    const ExecStatusType status = PQresultStatus(res);
    if (status != PGRES_COMMAND_OK && status != PGRES_TUPLES_OK) {
        fail(res, pg);
    }
    PQclear(res);
}

void migrate_blocking(detail::pool_conn& conn, std::span<const migration> migrations) {
    const std::lock_guard lock{conn.mu};
    PGconn* pg = conn.pg;
    exec_sql(pg, "CREATE TABLE IF NOT EXISTS schema_migrations "
                 "(name text PRIMARY KEY, applied_at timestamptz NOT NULL DEFAULT now())");

    for (const auto& migration : migrations) {
        const char* argv[] = {migration.name.c_str()};
        PGresult* check = PQexecParams(pg, "SELECT 1 FROM schema_migrations WHERE name = $1", 1,
                                       nullptr, argv, nullptr, nullptr, 0);
        if (check == nullptr) {
            fail(nullptr, pg);
        }
        if (PQresultStatus(check) != PGRES_TUPLES_OK) {
            fail(check, pg);
        }
        const bool applied = PQntuples(check) > 0;
        PQclear(check);
        if (applied) {
            continue;
        }
        exec_sql(pg, "BEGIN");
        try {
            exec_sql(pg, migration.sql);
            PGresult* record = PQexecParams(pg, "INSERT INTO schema_migrations (name) VALUES ($1)",
                                            1, nullptr, argv, nullptr, nullptr, 0);
            if (record == nullptr) {
                fail(nullptr, pg);
            }
            if (PQresultStatus(record) != PGRES_COMMAND_OK) {
                fail(record, pg);
            }
            PQclear(record);
            exec_sql(pg, "COMMIT");
        } catch (...) {
            try {
                exec_sql(pg, "ROLLBACK");
            } catch (const std::exception&) {
            }
            throw;
        }
    }
}

} // namespace

namespace {

// Cancelling with_transaction (awaiter destroyed mid-fn, shutdown only) would
// leak the busy conn forever: this releases it and flags a reset unless COMMIT ran.
struct tx_conn_lease {
    detail::pool_impl& pool;
    detail::pool_conn& conn;
    bool armed{true};

    void disarm() { armed = false; }
    ~tx_conn_lease() {
        if (!armed) {
            return;
        }
        {
            const std::lock_guard lock{conn.mu};
            conn.needs_reset = true;
        }
        pool.release(conn);
    }
};

} // namespace

session::session(detail::pool_conn& conn) : conn_(conn) {}

net::awaitable<result> session::query(std::string_view sql,
                                      std::vector<std::optional<std::string>> params) {
    co_return exec_params_blocking(conn_, std::string{sql}, params);
}

net::awaitable<result> session::exec(std::string_view sql) {
    co_return exec_plain_blocking(conn_, std::string{sql});
}

pool::pool(std::string dsn, unsigned connections, bool synchronous_commit)
    : impl_(std::make_unique<detail::pool_impl>(connections, dsn)) {
    for (unsigned i = 0; i < connections; ++i) {
        auto conn = std::make_unique<detail::pool_conn>();
        conn->pg = PQconnectdb(dsn.c_str());
        conn->synchronous_commit_off = !synchronous_commit;
        if (conn->pg == nullptr || PQstatus(conn->pg) != CONNECTION_OK) {
            const std::string message =
                conn->pg != nullptr ? PQerrorMessage(conn->pg) : "PQconnectdb failed";
            if (conn->pg != nullptr) {
                PQfinish(conn->pg);
            }
            throw error{std::format("postgres connection failed: {}", message)};
        }
        impl_->conns.push_back(std::move(conn));
    }
}

pool::~pool() = default;

pool::pool(pool&&) noexcept = default;
pool& pool::operator=(pool&&) noexcept = default;

net::awaitable<result> pool::query(std::string_view sql,
                                   std::vector<std::optional<std::string>> params) {
    co_return co_await net::co_spawn(
        impl_->workers,
        [this, sql = std::string{sql}, params = std::move(params)]() -> net::awaitable<result> {
            auto& conn = impl_->acquire();
            result out;
            try {
                out = exec_params_blocking(conn, sql, params);
            } catch (...) {
                impl_->release(conn);
                throw;
            }
            impl_->release(conn);
            co_return out;
        },
        net::use_awaitable);
}

net::awaitable<result> pool::exec(std::string_view sql) {
    co_return co_await net::co_spawn(
        impl_->workers,
        [this, sql = std::string{sql}]() -> net::awaitable<result> {
            auto& conn = impl_->acquire();
            result out;
            try {
                out = exec_plain_blocking(conn, sql);
            } catch (...) {
                impl_->release(conn);
                throw;
            }
            impl_->release(conn);
            co_return out;
        },
        net::use_awaitable);
}

net::awaitable<void>
pool::with_transaction(const std::function<net::awaitable<void>(session&)>& fn) {
    co_await net::co_spawn(
        impl_->workers,
        [this, &fn]() -> net::awaitable<void> {
            auto& conn = impl_->acquire();
            tx_conn_lease lease{.pool = *impl_, .conn = conn};
            try {
                const std::lock_guard lock{conn.mu};
                ensure_connected(conn);
                exec_sql(conn.pg, "BEGIN");
            } catch (...) {
                // BEGIN failed: the connection was never opened for business,
                // but it must go back to the pool or acquire() wedges forever.
                lease.disarm();
                impl_->release(conn);
                throw;
            }
            session tx{conn};
            try {
                co_await fn(tx);
                {
                    const std::lock_guard lock{conn.mu};
                    exec_sql(conn.pg, "COMMIT");
                }
            } catch (...) {
                try {
                    const std::lock_guard lock{conn.mu};
                    exec_sql(conn.pg, "ROLLBACK");
                } catch (const std::exception&) {
                }
                lease.disarm();
                impl_->release(conn);
                throw;
            }
            lease.disarm();
            impl_->release(conn);
            co_return;
        },
        net::use_awaitable);
}

net::awaitable<void> pool::migrate(std::span<const migration> migrations) {
    co_await net::co_spawn(
        impl_->workers,
        [this, migrations]() -> net::awaitable<void> {
            auto& conn = impl_->acquire();
            try {
                migrate_blocking(conn, migrations);
            } catch (...) {
                impl_->release(conn);
                throw;
            }
            impl_->release(conn);
            co_return;
        },
        net::use_awaitable);
}

net::thread_pool::executor_type pool::worker_executor() const noexcept {
    return impl_->workers.get_executor();
}

const std::string& pool::dsn() const noexcept {
    return impl_->dsn;
}

} // namespace ether::db
