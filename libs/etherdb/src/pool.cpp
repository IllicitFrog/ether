#include "ether/db/pool.hpp"

#include <atomic>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <cstdlib>
#include <format>
#include <libpq-fe.h>
#include <mutex>

namespace ether::db {
namespace net = boost::asio;

namespace detail {

struct pool_impl {
    struct conn {
        PGconn* pg{nullptr};
        std::mutex mu;
    };

    explicit pool_impl(unsigned connections) : workers(connections) { conns.reserve(connections); }
    ~pool_impl() {
        for (auto& entry : conns) {
            if (entry->pg != nullptr) {
                PQfinish(entry->pg);
            }
        }
    }

    net::thread_pool workers;
    std::vector<std::unique_ptr<conn>> conns;
    std::atomic<std::size_t> next{0};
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
            row row_value;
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

result exec_params_blocking(detail::pool_impl::conn& conn, const std::string& sql,
                            const std::vector<std::optional<std::string>>& params) {
    const std::lock_guard lock{conn.mu};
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

result exec_plain_blocking(detail::pool_impl::conn& conn, const std::string& sql) {
    const std::lock_guard lock{conn.mu};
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

bool statement_applied(PGconn* pg, const std::string& name) {
    const char* argv[] = {name.c_str()};
    PGresult* res = PQexecParams(pg, "SELECT 1 FROM schema_migrations WHERE name = $1", 1, nullptr,
                                 argv, nullptr, nullptr, 0);
    if (res == nullptr) {
        fail(nullptr, pg);
    }
    if (PQresultStatus(res) != PGRES_TUPLES_OK) {
        fail(res, pg);
    }
    const bool applied = PQntuples(res) > 0;
    PQclear(res);
    return applied;
}

void record_migration(PGconn* pg, const std::string& name) {
    const char* argv[] = {name.c_str()};
    PGresult* res = PQexecParams(pg, "INSERT INTO schema_migrations (name) VALUES ($1)", 1, nullptr,
                                 argv, nullptr, nullptr, 0);
    if (res == nullptr) {
        fail(nullptr, pg);
    }
    if (PQresultStatus(res) != PGRES_COMMAND_OK) {
        fail(res, pg);
    }
    PQclear(res);
}

void migrate_blocking(detail::pool_impl::conn& conn, std::span<const migration> migrations) {
    const std::lock_guard lock{conn.mu};
    PGconn* pg = conn.pg;
    exec_sql(pg, "CREATE TABLE IF NOT EXISTS schema_migrations "
                 "(name text PRIMARY KEY, applied_at timestamptz NOT NULL DEFAULT now())");

    for (const auto& migration : migrations) {
        if (statement_applied(pg, migration.name)) {
            continue;
        }
        exec_sql(pg, "BEGIN");
        try {
            exec_sql(pg, migration.sql);
            record_migration(pg, migration.name);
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

pool::pool(std::string dsn, unsigned connections)
    : impl_(std::make_unique<detail::pool_impl>(connections)) {
    for (unsigned i = 0; i < connections; ++i) {
        auto conn = std::make_unique<detail::pool_impl::conn>();
        conn->pg = PQconnectdb(dsn.c_str());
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
    auto& conn = *impl_->conns[impl_->next.fetch_add(1) % impl_->conns.size()];
    co_return co_await net::co_spawn(
        impl_->workers,
        [&conn, sql = std::string{sql}, params = std::move(params)]() -> net::awaitable<result> {
            co_return exec_params_blocking(conn, sql, params);
        },
        net::use_awaitable);
}

net::awaitable<result> pool::exec(std::string_view sql) {
    auto& conn = *impl_->conns[impl_->next.fetch_add(1) % impl_->conns.size()];
    co_return co_await net::co_spawn(
        impl_->workers,
        [&conn, sql = std::string{sql}]() -> net::awaitable<result> {
            co_return exec_plain_blocking(conn, sql);
        },
        net::use_awaitable);
}

net::awaitable<void> pool::migrate(std::span<const migration> migrations) {
    auto& conn = *impl_->conns.front();
    co_await net::co_spawn(
        impl_->workers,
        [&conn, migrations]() -> net::awaitable<void> {
            migrate_blocking(conn, migrations);
            co_return;
        },
        net::use_awaitable);
}

bool pool::healthy() const {
    for (const auto& conn : impl_->conns) {
        const std::lock_guard lock{conn->mu};
        if (PQstatus(conn->pg) != CONNECTION_OK) {
            return false;
        }
    }
    return true;
}

} // namespace ether::db
