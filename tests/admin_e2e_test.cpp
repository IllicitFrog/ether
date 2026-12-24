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
#include <ether/sync/routes.hpp>

#include "support.hpp"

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
namespace db = ether::db;

using body_request = http::request<http::string_body>;
using body_response = http::response<http::string_body>;

struct admin_stack {
    ether::http::registry metrics;
    ether::http::router api;
    ether::http::ws_hub hub;
    ether::store::store storage;
    net::io_context io;
    std::unique_ptr<ether::http::server> server;
    std::thread runner;
    std::string port;

    explicit admin_stack(db::pool& pool, const std::filesystem::path& store_root)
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

    ~admin_stack() {
        server->stop();
        io.stop();
        if (runner.joinable()) {
            runner.join();
        }
    }
};

} // namespace

TEST_CASE("admin api manages users, gc and audit log") {
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.migrate(db::embedded_migrations()));
    ether::test::run(pool.exec("TRUNCATE chunks, users, spaces, nodes, versions, journal, "
                               "chunk_refs, shares, grants, groups, group_members, "
                               "board_posts, photo_meta, photo_thumbnails, audit_log "
                               "CASCADE"));
    temp_dir store{"ether-admin-"};
    admin_stack s{pool, store.path};

    // Register a regular user and promote to admin for the test.
    REQUIRE(
        send(s.port, http::verb::post, "/api/v1/auth/register", "",
             json::serialize(json::object{{"username", "boss"}, {"password", "admin pass 123"}}))
            .result_int() == 201);
    const auto boss_login =
        send(s.port, http::verb::post, "/api/v1/auth/login", "",
             json::serialize(json::object{{"username", "boss"}, {"password", "admin pass 123"}}));
    const std::string boss_token =
        std::string{json::parse(boss_login.body()).as_object().at("token").as_string()};

    // Regular users are rejected from /api/v1/admin/*.
    CHECK(send(s.port, http::verb::get, "/api/v1/admin/stats", boss_token).result_int() == 403);

    // Promote boss to admin.
    ether::test::run(pool.exec("UPDATE users SET role = 'admin' WHERE username = 'boss'"));

    const auto stats = send(s.port, http::verb::get, "/api/v1/admin/stats", boss_token);
    REQUIRE(stats.result_int() == 200);
    CHECK(json::parse(stats.body()).as_object().at("users").as_int64() == 1);

    // Create a second user, log them in, then disable them and verify lockout.
    const auto created = send(s.port, http::verb::post, "/api/v1/admin/users", boss_token,
                              json::serialize(json::object{{"username", "bob"},
                                                           {"email", "bob@example.com"},
                                                           {"password", "bob pass 123"},
                                                           {"quota_bytes", 1024 * 1024}}));
    REQUIRE(created.result_int() == 201);
    const std::string bob_id =
        std::string{json::parse(created.body()).as_object().at("id").as_string()};

    const auto bob_login =
        send(s.port, http::verb::post, "/api/v1/auth/login", "",
             json::serialize(json::object{{"username", "bob"}, {"password", "bob pass 123"}}));
    REQUIRE(bob_login.result_int() == 200);
    const std::string bob_token =
        std::string{json::parse(bob_login.body()).as_object().at("token").as_string()};

    // Presence: the acting admin is online (fresh activity); bob has only a
    // fresh login, which stamps nothing until he calls the api; backdated
    // session activity reads as away.
    {
        const auto member_presence = [&](const std::string& username) -> std::string {
            const auto users = json::parse(
                send(s.port, http::verb::get, "/api/v1/admin/users", boss_token).body());
            for (const auto& u : users.as_array()) {
                if (u.as_object().at("username").as_string() == username) {
                    return std::string{u.as_object().at("presence").as_string()};
                }
            }
            return "missing";
        };
        CHECK(member_presence("boss") == "online");
        CHECK(member_presence("bob") == "");
        ether::test::run(pool.exec("UPDATE sessions SET last_used_at = "
                                   "now() - interval '10 minutes' WHERE user_id = "
                                   "(SELECT id FROM users WHERE username = 'bob')"));
        CHECK(member_presence("bob") == "away");
    }

    REQUIRE(send(s.port, http::verb::patch, "/api/v1/admin/users/" + bob_id, boss_token,
                 json::serialize(json::object{{"disabled", true}}))
                .result_int() == 200);
    CHECK(send(s.port, http::verb::get, "/api/v1/me", bob_token).result_int() == 401);
    CHECK(send(s.port, http::verb::post, "/api/v1/auth/login", "",
               json::serialize(json::object{{"username", "bob"}, {"password", "bob pass 123"}}))
              .result_int() == 401);

    // Space kinds are a closed set now: unknown kinds are rejected.
    CHECK(send(s.port, http::verb::post, "/api/v1/spaces", boss_token,
               json::serialize(json::object{{"name", "Blocked"}, {"kind", "recipes"}}))
              .result_int() == 400);
    CHECK(send(s.port, http::verb::post, "/api/v1/spaces", boss_token,
               json::serialize(json::object{{"name", "Notes"}, {"kind", "board"}}))
              .result_int() == 201);

    // Approval mode: new registrations wait for admin approval before login.
    REQUIRE(send(s.port, http::verb::patch, "/api/v1/admin/settings", boss_token,
                 json::serialize(json::object{{"registration_mode", "approval"}}))
                .result_int() == 200);
    const auto pending =
        send(s.port, http::verb::post, "/api/v1/auth/register", "",
             json::serialize(json::object{{"username", "new"}, {"password", "new pass 123"}}));
    REQUIRE(pending.result_int() == 201);
    const auto pending_obj = json::parse(pending.body()).as_object();
    CHECK(!pending_obj.at("approved").as_bool());
    const std::string new_id = std::string{pending_obj.at("id").as_string()};
    CHECK(send(s.port, http::verb::post, "/api/v1/auth/login", "",
               json::serialize(json::object{{"username", "new"}, {"password", "new pass 123"}}))
              .result_int() == 403);
    REQUIRE(send(s.port, http::verb::patch, "/api/v1/admin/users/" + new_id, boss_token,
                 json::serialize(json::object{{"approved", true}}))
                .result_int() == 200);
    const auto new_login =
        send(s.port, http::verb::post, "/api/v1/auth/login", "",
             json::serialize(json::object{{"username", "new"}, {"password", "new pass 123"}}));
    REQUIRE(new_login.result_int() == 200);
    const std::string new_token =
        std::string{json::parse(new_login.body()).as_object().at("token").as_string()};

    // Declining a pending registration removes the account outright.
    const auto declined =
        send(s.port, http::verb::post, "/api/v1/auth/register", "",
             json::serialize(json::object{{"username", "nope"}, {"password", "no pass 123"}}));
    REQUIRE(declined.result_int() == 201);
    const std::string nope_id =
        std::string{json::parse(declined.body()).as_object().at("id").as_string()};
    REQUIRE(
        send(s.port, http::verb::delete_, "/api/v1/admin/users/" + nope_id + "?purge=1", boss_token)
            .result_int() == 204);
    CHECK(send(s.port, http::verb::get, "/api/v1/users", boss_token).body().find("\"nope\"") ==
          std::string::npos);

    // User directory lists active approved non-deleted users excluding self,
    // keyed by username with the optional email riding along.
    const auto dir = send(s.port, http::verb::get, "/api/v1/users", boss_token);
    REQUIRE(dir.result_int() == 200);
    CHECK(dir.body().find("\"new\"") != std::string::npos);
    CHECK(dir.body().find("\"bob\"") == std::string::npos); // disabled

    // User soft-delete revokes sessions and blocks login; restore brings them back;
    // grace = 0 wipes the user and their spaces immediately.
    REQUIRE(send(s.port, http::verb::delete_, "/api/v1/admin/users/" + new_id, boss_token)
                .result_int() == 204);
    CHECK(send(s.port, http::verb::get, "/api/v1/me", new_token).result_int() == 401);
    REQUIRE(send(s.port, http::verb::post, "/api/v1/admin/users/" + new_id + "/restore", boss_token,
                 "{}")
                .result_int() == 200);
    REQUIRE(send(s.port, http::verb::patch, "/api/v1/admin/settings", boss_token,
                 json::serialize(json::object{{"user_grace_days", 0}}))
                .result_int() == 200);
    REQUIRE(send(s.port, http::verb::delete_, "/api/v1/admin/users/" + new_id, boss_token)
                .result_int() == 204);
    CHECK(send(s.port, http::verb::post, "/api/v1/admin/users/" + new_id + "/restore", boss_token,
               "{}")
              .result_int() == 404);

    // Restore defaults so subsequent tests sharing the DB start in public mode.
    REQUIRE(send(s.port, http::verb::patch, "/api/v1/admin/settings", boss_token,
                 json::serialize(
                     json::object{{"registration_mode", "public"}, {"user_grace_days", 30}}))
                .result_int() == 200);

    // purge=1 force-deletes a user already inside the grace window; a live
    // user must be deleted first.
    const auto rushed =
        send(s.port, http::verb::post, "/api/v1/auth/register", "",
             json::serialize(json::object{{"username", "rushed"}, {"password", "rush pass 123"}}));
    REQUIRE(rushed.result_int() == 201);
    const std::string rushed_id =
        std::string{json::parse(rushed.body()).as_object().at("id").as_string()};
    CHECK(send(s.port, http::verb::delete_, "/api/v1/admin/users/" + rushed_id + "?purge=1",
               boss_token)
              .result_int() == 409);
    REQUIRE(send(s.port, http::verb::delete_, "/api/v1/admin/users/" + rushed_id, boss_token)
                .result_int() == 204);
    REQUIRE(send(s.port, http::verb::delete_, "/api/v1/admin/users/" + rushed_id + "?purge=1",
                 boss_token)
                .result_int() == 204);
    CHECK(send(s.port, http::verb::post, "/api/v1/admin/users/" + rushed_id + "/restore",
               boss_token, "{}")
              .result_int() == 404);
    CHECK(send(s.port, http::verb::get, "/api/v1/users", boss_token).body().find("\"rushed\"") ==
          std::string::npos);

    // Vault reset: the admin escape hatch for a user who lost both the master
    // password and the recovery code — the vault and its items are deleted so
    // the account is not stuck with a dead vault.
    const auto locked = send(
        s.port, http::verb::post, "/api/v1/auth/register", "",
        json::serialize(json::object{{"username", "locked"}, {"password", "locked pass 123"}}));
    REQUIRE(locked.result_int() == 201);
    const std::string locked_id =
        std::string{json::parse(locked.body()).as_object().at("id").as_string()};
    const auto locked_login = send(
        s.port, http::verb::post, "/api/v1/auth/login", "",
        json::serialize(json::object{{"username", "locked"}, {"password", "locked pass 123"}}));
    const std::string locked_token =
        std::string{json::parse(locked_login.body()).as_object().at("token").as_string()};
    REQUIRE(send(s.port, http::verb::post, "/api/v1/vault", locked_token,
                 json::serialize(json::object{{"salt", "abcdef01"},
                                              {"iterations", 600000},
                                              {"check_blob", "iv:ct"},
                                              {"recovery_salt", "11223344"},
                                              {"recovery_blob", "code-wrapped"}}))
                .result_int() == 201);
    REQUIRE(send(s.port, http::verb::post, "/api/v1/vault/items", locked_token,
                 json::serialize(json::object{{"blob", "YmxvYg=="}, {"iv", "aXY="}}))
                .result_int() == 201);

    // Non-admins may not reset vaults; the users list flags vault owners.
    CHECK(send(s.port, http::verb::delete_, "/api/v1/admin/users/" + locked_id + "/vault",
               locked_token)
              .result_int() == 403);
    const auto with_vault = send(s.port, http::verb::get, "/api/v1/admin/users", boss_token);
    REQUIRE(with_vault.result_int() == 200);
    CHECK(with_vault.body().find("\"has_vault\":true") != std::string::npos);
    REQUIRE(
        send(s.port, http::verb::delete_, "/api/v1/admin/users/" + locked_id + "/vault", boss_token)
            .result_int() == 204);
    CHECK(send(s.port, http::verb::get, "/api/v1/vault", locked_token).result_int() == 404);
    CHECK(json::parse(send(s.port, http::verb::get, "/api/v1/vault/items", locked_token).body())
              .as_array()
              .empty());
    CHECK(
        send(s.port, http::verb::delete_, "/api/v1/admin/users/" + locked_id + "/vault", boss_token)
            .result_int() == 404);
    // After a reset the user starts clean and can create a fresh vault.
    REQUIRE(send(s.port, http::verb::post, "/api/v1/vault", locked_token,
                 json::serialize(json::object{
                     {"salt", "abcdef02"},
                     {"iterations", 600000},
                     {"check_blob", "iv:ct2"},
                 }))
                .result_int() == 201);
    const auto after_reset = send(s.port, http::verb::get, "/api/v1/admin/users", boss_token);
    CHECK(after_reset.body().find("\"has_vault\":true") != std::string::npos);

    // GC.
    REQUIRE(send(s.port, http::verb::post, "/api/v1/admin/gc", boss_token, "{}").result_int() ==
            200);

    // Audit log recorded the admin actions.
    const auto audit = send(s.port, http::verb::get, "/api/v1/admin/audit?limit=50", boss_token);
    REQUIRE(audit.result_int() == 200);
    CHECK(audit.body().find("admin.user.create") != std::string::npos);
    CHECK(audit.body().find("admin.gc") != std::string::npos);
    CHECK(audit.body().find("admin.user.vault_reset") != std::string::npos);

    // Newest-first ordering is numeric: alternating real-diff settings saves
    // push ids past the digit boundary, where a text sort would order 9
    // above 10 and the newest entries would fall off page one.
    for (int i = 0; i < 12; ++i) {
        REQUIRE(send(s.port, http::verb::patch, "/api/v1/admin/settings", boss_token,
                     json::serialize(json::object{{"feed_poll_minutes", i % 2 == 0 ? 7 : 8}}))
                    .result_int() == 200);
    }
    const auto ordered = send(s.port, http::verb::get, "/api/v1/admin/audit?limit=100", boss_token);
    REQUIRE(ordered.result_int() == 200);
    const auto entries = json::parse(ordered.body()).as_object().at("entries").as_array();
    REQUIRE(entries.size() >= 11);
    bool descending = true;
    std::int64_t previous = 0;
    for (const auto& entry : entries) {
        const std::int64_t id = entry.as_object().at("id").as_int64();
        if (previous != 0 && id >= previous) {
            descending = false;
        }
        previous = id;
    }
    CHECK(descending);

    // Admin-initiated password recovery: temporary password, sessions revoked,
    // rotation forced at next login.
    const auto carol =
        send(s.port, http::verb::post, "/api/v1/auth/register", "",
             json::serialize(json::object{{"username", "carol"}, {"password", "carol pass 123"}}));
    REQUIRE(carol.result_int() == 201);
    const std::string carol_id =
        std::string{json::parse(carol.body()).as_object().at("id").as_string()};
    const auto carol_login =
        send(s.port, http::verb::post, "/api/v1/auth/login", "",
             json::serialize(json::object{{"username", "carol"}, {"password", "carol pass 123"}}));
    const std::string carol_token =
        std::string{json::parse(carol_login.body()).as_object().at("token").as_string()};
    REQUIRE(send(s.port, http::verb::get, "/api/v1/spaces", carol_token).result_int() == 200);

    const auto reset = send(s.port, http::verb::patch, "/api/v1/admin/users/" + carol_id,
                            boss_token, json::serialize(json::object{{"password", "temp pass 1"}}));
    REQUIRE(reset.result_int() == 200);
    CHECK(json::parse(reset.body()).as_object().at("must_change_password").as_bool());
    // Every session died with the reset.
    CHECK(send(s.port, http::verb::get, "/api/v1/me", carol_token).result_int() == 401);

    const auto relogin =
        send(s.port, http::verb::post, "/api/v1/auth/login", "",
             json::serialize(json::object{{"username", "carol"}, {"password", "temp pass 1"}}));
    REQUIRE(relogin.result_int() == 200);
    const std::string carol_new =
        std::string{json::parse(relogin.body()).as_object().at("token").as_string()};
    CHECK(json::parse(relogin.body())
              .as_object()
              .at("user")
              .as_object()
              .at("must_change_password")
              .as_bool());
    // The flagged account is locked out of everything but rotation (and /me).
    const auto blocked = send(s.port, http::verb::get, "/api/v1/spaces", carol_new);
    REQUIRE(blocked.result_int() == 403);
    CHECK(json::parse(blocked.body()).as_object().at("title").as_string() ==
          "Password change required");
    REQUIRE(send(s.port, http::verb::get, "/api/v1/me", carol_new).result_int() == 200);
    CHECK(send(s.port, http::verb::get, "/api/v1/admin/audit?limit=200", boss_token)
              .body()
              .find("admin.user.reset_password") != std::string::npos);

    REQUIRE(send(s.port, http::verb::post, "/api/v1/auth/password", carol_new,
                 json::serialize(
                     json::object{{"current", "temp pass 1"}, {"next", "carol brand new pass"}}))
                .result_int() == 204);
    // Same session survives the rotation and is unrestricted afterwards.
    REQUIRE(send(s.port, http::verb::get, "/api/v1/spaces", carol_new).result_int() == 200);
    CHECK_FALSE(json::parse(send(s.port, http::verb::get, "/api/v1/me", carol_new).body())
                    .as_object()
                    .at("must_change_password")
                    .as_bool());
}
