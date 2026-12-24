#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <string>

#include <ether/auth/sessions.hpp>
#include <ether/db/migrations.hpp>
#include <ether/db/pool.hpp>

#include "support.hpp"

namespace {

namespace auth = ether::auth;
namespace db = ether::db;

} // namespace

TEST_CASE("migrations are idempotent") {
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.migrate(db::embedded_migrations()));
    ether::test::run(pool.migrate(db::embedded_migrations()));

    // Both runs must land every embedded migration, recorded once (the name PK
    // rules out dupes). Rows for migrations since dropped from the tree are
    // database history, not failures — so compare by membership, not count.
    const auto res = ether::test::run(pool.query("SELECT name FROM schema_migrations"));
    for (const auto& migration : db::embedded_migrations()) {
        CAPTURE(migration.name);
        REQUIRE(std::any_of(res.rows.begin(), res.rows.end(), [&](const auto& row) {
            return row.cells.at(0).value_or("") == migration.name;
        }));
    }
}

TEST_CASE("duplicate usernames are rejected with a unique violation") {
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.exec("TRUNCATE users, sessions CASCADE"));

    bool threw = false;
    try {
        // username is citext: case differences still collide.
        (void)ether::test::run(auth::create_user(pool, "dup", "", "hash-a"));
        (void)ether::test::run(auth::create_user(pool, "DUP", "", "hash-b"));
    } catch (const db::error& err) {
        threw = true;
        WARN("caught db error: " << err.what());
        CHECK(err.sqlstate() == "23505");
    }
    REQUIRE(threw);
}

TEST_CASE("local emails stay unique per account") {
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.exec("TRUNCATE users, sessions CASCADE"));

    bool threw = false;
    try {
        (void)ether::test::run(auth::create_user(pool, "dup-a", "box@example.com", "hash-a"));
        (void)ether::test::run(auth::create_user(pool, "dup-b", "BOX@example.com", "hash-b"));
    } catch (const db::error& err) {
        threw = true;
        CHECK(err.sqlstate() == "23505");
    }
    REQUIRE(threw);
}

TEST_CASE("sessions round-trip and revoke") {
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.exec("TRUNCATE users, sessions CASCADE"));

    const auto user = ether::test::run(auth::create_user(pool, "sess", "sess@example.com", "hash"));
    const auto token = ether::test::run(auth::issue_session(pool, user.id, std::chrono::hours{1}));
    REQUIRE(token.size() == 64);

    const auto resolved = ether::test::run(auth::resolve_session(pool, token));
    REQUIRE(resolved.has_value());
    CHECK(resolved->username == "sess");
    CHECK(resolved->email == "sess@example.com");

    CHECK(ether::test::run(auth::revoke_session(pool, token)));
    CHECK_FALSE(ether::test::run(auth::resolve_session(pool, token)).has_value());
}

TEST_CASE("tokens are stored hashed, never in the clear") {
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.exec("TRUNCATE users, sessions CASCADE"));

    const auto user = ether::test::run(auth::create_user(pool, "hashcheck", "", "hash"));
    const auto token = ether::test::run(auth::issue_session(pool, user.id, std::chrono::hours{1}));
    const auto res = ether::test::run(pool.query("SELECT token_hash FROM sessions"));
    REQUIRE(res.rows.size() == 1);
    const auto stored = res.rows[0].cells.at(0).value();
    CHECK(stored != token);
    CHECK(stored == auth::sha256_hex(token));
}

TEST_CASE("expired sessions are pruned, live ones survive") {
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.exec("TRUNCATE users, sessions CASCADE"));

    const auto user = ether::test::run(auth::create_user(pool, "prune-me", "", "hash"));
    ether::test::run(pool.query("INSERT INTO sessions (user_id, token_hash, expires_at) "
                                "VALUES ($1::uuid, 'dead', now() - interval '1 hour'), "
                                "($1::uuid, 'alive', now() + interval '1 hour')",
                                {user.id}));
    CHECK(ether::test::run(auth::prune_expired_sessions(pool)) >= 1);
    const auto left = ether::test::run(pool.query("SELECT token_hash FROM sessions"));
    bool alive_stays = false;
    for (const auto& row : left.rows) {
        REQUIRE(*row.cells.at(0) != "dead");
        alive_stays = alive_stays || *row.cells.at(0) == "alive";
    }
    CHECK(alive_stays);
}

TEST_CASE("with_transaction commits and rolls back atomically") {
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.exec("TRUNCATE users, sessions CASCADE"));

    ether::test::run(pool.with_transaction([](db::session& tx) -> db::net::awaitable<void> {
        co_await tx.query("INSERT INTO users (username, pass_hash) VALUES ('tx', 'h')");
    }));
    auto rows = ether::test::run(pool.query("SELECT count(*) FROM users"));
    CHECK(*rows.rows[0].cells[0] == "1");

    bool threw = false;
    try {
        ether::test::run(pool.with_transaction([](db::session& tx) -> db::net::awaitable<void> {
            co_await tx.query("INSERT INTO users (username, pass_hash) VALUES ('gone', 'h')");
            throw std::runtime_error{"abort"};
        }));
    } catch (const std::runtime_error&) {
        threw = true;
    }
    REQUIRE(threw);
    rows = ether::test::run(pool.query("SELECT count(*) FROM users"));
    CHECK(*rows.rows[0].cells[0] == "1");
}
