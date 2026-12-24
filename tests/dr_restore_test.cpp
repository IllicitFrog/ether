// Disaster-recovery round trip at the route level: dump the server, wipe the
// live data, rebuild through the restore-mode endpoints (objects, dump
// pieces, finalize) and apply — the restored database serves the original
// content again. The apply's restart hook is a no-op here; etherd's real
// hook exits for systemd.

#include <boost/json.hpp>
#include <catch2/catch_test_macros.hpp>
#include <ether/content/hash.hpp>
#include <filesystem>
#include <random>
#include <span>
#include <system_error>

#include "native_support.hpp"

namespace db = ether::db;

namespace {

namespace beast = boost::beast;
namespace http = beast::http;
namespace json = boost::json;
namespace net = boost::asio;

using ether::test::body_request;
using ether::test::body_response;
using ether::test::login_token;
using ether::test::native_stack;
using ether::test::send;
using ether::test::temp_dir;
using ether::test::upload_file;

const char* kTestHash = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";

std::vector<std::byte> make_random(std::size_t size, std::uint64_t seed) {
    std::mt19937_64 rng{seed};
    std::vector<std::byte> out;
    out.reserve(size);
    for (std::size_t i = 0; i < size; ++i) {
        out.push_back(static_cast<std::byte>(rng() & 0xFF));
    }
    return out;
}

} // namespace

TEST_CASE("disaster recovery: dump, wipe, restore-mode rebuild") {
    if (std::system("pg_dump --version >/dev/null 2>&1") != 0 ||
        std::system("pg_restore --version >/dev/null 2>&1") != 0) {
        SKIP(); // the DR flow shells out to the postgres client tools
    }
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.migrate(db::embedded_migrations()));
    ether::test::run(pool.exec("TRUNCATE chunks, users, spaces, nodes, versions, journal, "
                               "chunk_refs, shares, grants, groups, group_members, "
                               "board_posts, photo_meta, photo_thumbnails, audit_log, "
                               "wopi_tokens, wopi_locks, settings, conversations, "
                               "conversation_members, messages, chat_identities, "
                               "conversation_keys, vaults, vault_items CASCADE"));
    temp_dir store{"ether-dr-store-"};
    native_stack s{pool, store.path};

    // One registered admin keeps restore mode open (the gate is users <= 1
    // and zero spaces — a fresh install that nobody has started using).
    REQUIRE(
        send(s.port, http::verb::post, "/api/v1/auth/register", "",
             json::serialize(json::object{{"username", "dradmin"}, {"password", "dr pass one"}}))
            .result_int() == 201);
    const std::string token = login_token(s.port, "dradmin", "dr pass one");
    REQUIRE(!token.empty());
    // The DR endpoints are admin-only; promote the fresh server's first user.
    ether::test::run(pool.exec("UPDATE users SET role = 'admin' WHERE username = 'dradmin'"));

    const auto sid = std::string{
        json::parse(send(s.port, http::verb::post, "/api/v1/spaces", token,
                         json::serialize(json::object{{"name", "Survivors"}, {"kind", "files"}}))
                        .body())
            .as_object()
            .at("id")
            .as_string()};
    const std::vector<std::byte> payload = make_random(300'000, 41);
    upload_file(s.port, token, sid, "survivor.bin", payload);

    // A server with data refuses the restore write side outright.
    {
        const auto res =
            send(s.port, http::verb::put, "/api/v1/admin/store/objects/" + std::string{kTestHash},
                 token, std::string(32, 'x'));
        CHECK(res.result_int() == 409);
    }

    // ---- dump ---------------------------------------------------------------
    const auto dumped = send(s.port, http::verb::post, "/api/v1/admin/backup/db", token, "");
    REQUIRE(dumped.result_int() == 200);
    const std::string dump_text = dumped.body();
    // Custom-format dumps start with the PGDMP magic; the file's content rows
    // are metadata — chunk bytes live in the object store, not the database.
    REQUIRE(dump_text.size() > 5);
    CHECK(dump_text.compare(0, 5, "PGDMP") == 0);

    // ---- wipe (the disaster) ------------------------------------------------
    ether::test::run(pool.exec("TRUNCATE spaces, nodes, versions, journal, chunk_refs, shares, "
                               "grants, groups, group_members, board_posts, photo_meta, "
                               "photo_thumbnails, audit_log, wopi_tokens, wopi_locks, settings, "
                               "conversations, conversation_members, messages, chat_identities, "
                               "conversation_keys, vaults, vault_items CASCADE"));
    // users + sessions survive, so the token keeps working.

    const auto status = [&] {
        return json::parse(
                   send(s.port, http::verb::get, "/api/v1/admin/restore/status", token, "").body())
            .as_object();
    };
    CHECK(status().at("restore_mode").as_bool() == true);

    // ---- restore-mode rebuild ----------------------------------------------
    // The manifest of what the store must hold, fetched through the route.
    std::vector<std::string> hashes;
    std::optional<std::string> after;
    do {
        std::string target = "/api/v1/admin/store/manifest?limit=2000";
        if (after.has_value()) {
            target += "&after=" + *after;
        }
        const auto page =
            json::parse(send(s.port, http::verb::get, target, token, "").body()).as_object();
        for (const auto& h : page.at("hashes").as_array()) {
            hashes.emplace_back(std::string{h.as_string()});
        }
        if (page.at("next").is_string()) {
            after = std::string{page.at("next").as_string()};
        } else {
            after.reset();
        }
    } while (after.has_value());
    REQUIRE(hashes.size() >= 1);

    // Round trip one object through GET -> PUT (idempotent for existing).
    std::string object_hash;
    for (const auto& hash : hashes) {
        const auto got =
            send(s.port, http::verb::get, "/api/v1/admin/store/objects/" + hash, token, "");
        REQUIRE(got.result_int() == 200);
        const auto put =
            send(s.port, http::verb::put, "/api/v1/admin/store/objects/" + hash, token, got.body());
        REQUIRE(put.result_int() == 204);
        object_hash = hash;
    }

    // Malformed hashes are path-traversal attempts, not chunks.
    // Malformed hashes are path-traversal attempts: the router or the route
    // must refuse them before any filesystem path is built.
    {
        const auto res =
            send(s.port, http::verb::get, "/api/v1/admin/store/objects/..%2Fescape", token, "");
        CHECK((res.result_int() == 400 || res.result_int() == 404));
    }

    // The master key rides along when the store is encrypted.
    const auto key_res = send(s.port, http::verb::get, "/api/v1/admin/store/key", token, "");
    if (key_res.result_int() == 200) {
        REQUIRE(send(s.port, http::verb::put, "/api/v1/admin/restore/key", token, key_res.body())
                    .result_int() == 204);
    }

    // The dump goes back in pieces; the CLI's shape is 4 MiB each.
    constexpr std::size_t kPiece = 4 * 1024 * 1024;
    const unsigned piece_count = static_cast<unsigned>((dump_text.size() + kPiece - 1) / kPiece);
    for (unsigned seq = 0; seq < piece_count; ++seq) {
        const auto begin = seq * kPiece;
        const auto end = std::min(dump_text.size(), begin + kPiece);
        const std::string piece = dump_text.substr(begin, end - begin);
        REQUIRE(send(s.port, http::verb::put, "/api/v1/admin/restore/db/" + std::to_string(seq),
                     token, piece)
                    .result_int() == 204);
    }

    // A wrong object count cannot seal an incomplete restore.
    {
        const auto bad = send(s.port, http::verb::post, "/api/v1/admin/restore/finalize", token,
                              json::serialize(json::object{{"dump_size", dump_text.size()},
                                                           {"dump_blake3", ""},
                                                           {"objects", hashes.size() + 1}}));
        CHECK(bad.result_int() == 422);
    }

    ether::store::hasher h;
    h.update(std::span<const std::byte>{reinterpret_cast<const std::byte*>(dump_text.data()),
                                        dump_text.size()});
    const std::string dump_hex = ether::store::to_hex(h.finish());
    const auto finalized = send(s.port, http::verb::post, "/api/v1/admin/restore/finalize", token,
                                json::serialize(json::object{{"dump_size", dump_text.size()},
                                                             {"dump_blake3", dump_hex},
                                                             {"objects", hashes.size()}}));
    REQUIRE(finalized.result_int() == 200);
    CHECK(json::parse(finalized.body()).as_object().at("dump_blake3").as_string() == dump_hex);

    // ---- apply (the admin page's button) -----------------------------------
    // The hook is a no-op in tests; etherd's real one exits for systemd.
    const auto applied = send(s.port, http::verb::post, "/api/v1/admin/restore/apply", token, "{}");
    REQUIRE(applied.result_int() == 200);
    CHECK(json::parse(applied.body()).as_object().at("applied").as_bool());

    // The restored database serves the original content again; the dump's
    // session row keeps the token valid across the import.
    const auto spaces = send(s.port, http::verb::get, "/api/v1/spaces", token, "");
    REQUIRE(spaces.result_int() == 200);
    const auto space_list = json::parse(spaces.body()).as_array();
    REQUIRE(space_list.size() == 1);
    CHECK(std::string{space_list[0].as_object().at("name").as_string()} == "Survivors");
    const std::string restored_sid = std::string{space_list[0].as_object().at("id").as_string()};
    const auto children =
        send(s.port, http::verb::get, "/api/v1/spaces/" + restored_sid + "/nodes?parent_id=root",
             token, "");
    REQUIRE(children.result_int() == 200);
    const auto kids = json::parse(children.body()).as_array();
    REQUIRE(kids.size() == 1);
    CHECK(std::string{kids[0].as_object().at("name").as_string()} == "survivor.bin");
    const auto content =
        send(s.port, http::verb::get,
             "/api/v1/nodes/" + std::string{kids[0].as_object().at("id").as_string()} + "/content",
             token, "");
    REQUIRE(content.result_int() == 200);
    CHECK(content.body().size() == payload.size());
}
