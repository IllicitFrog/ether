// Account backup/restore round-trip: an in-process etherd builds an archive
// from a lived-in instance and rebuilds it elsewhere (see scripts/restore.sh).

#include <boost/json.hpp>
#include <catch2/catch_test_macros.hpp>

#include "native_support.hpp"

namespace {

namespace beast = boost::beast;
namespace http = beast::http;
namespace net = boost::asio;
namespace json = boost::json;

using ether::test::body_request;
using ether::test::body_response;
using ether::test::login_token;
using ether::test::make_zip;
using ether::test::make_zip_mixed;
using ether::test::native_env;
using ether::test::native_stack;
using ether::test::send;
using ether::test::send_raw;
using ether::test::send_with_headers;
using ether::test::temp_dir;
using ether::test::upload_file;

namespace db = ether::db;

} // namespace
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

TEST_CASE("user backup exports recipe spaces with book membership") {
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.migrate(db::embedded_migrations()));
    ether::test::run(pool.exec("TRUNCATE chunks, users, spaces, nodes, versions, journal, "
                               "chunk_refs, shares, grants, groups, group_members, "
                               "board_posts, photo_meta, photo_thumbnails, audit_log, "
                               "wopi_tokens, wopi_locks, settings, recipe_books, "
                               "recipe_book_members, recipe_images, recipes CASCADE"));
    temp_dir store{"ether-native-backup-recipe-"};
    native_stack s{pool, store.path};

    REQUIRE(send(s.port, http::verb::post, "/api/v1/auth/register", "",
                 json::serialize(
                     json::object{{"username", "recipe-backup"}, {"password", "recipe pass 1"}}))
                .result_int() == 201);
    const std::string token = login_token(s.port, "recipe-backup", "recipe pass 1");
    REQUIRE(!token.empty());
    const std::string uid =
        std::string{json::parse(send(s.port, http::verb::get, "/api/v1/me", token).body())
                        .as_object()
                        .at("id")
                        .as_string()};
    const std::string sid = std::string{
        json::parse(send(s.port, http::verb::post, "/api/v1/spaces", token,
                         json::serialize(json::object{{"name", "Kitchen"}, {"kind", "recipe"}}))
                        .body())
            .as_object()
            .at("id")
            .as_string()};

    // Books are a membership table since migration 021: the export used to
    // join the dropped recipes.book_id column and 500 every recipe space.
    const ether::auth::user actor{.id = uid, .username = "recipe-backup"};
    const auto book =
        ether::test::run(ether::sync::create_recipe_book(pool, actor, sid, "Dinners"));
    ether::sync::recipe_input input;
    input.title = "Pancakes";
    input.book_ids = {book.id};
    input.ingredients = {"flour", "milk"};
    input.steps = {"mix", "fry"};
    input.servings = "4";
    const auto made = ether::test::run(ether::sync::create_recipe(pool, actor, sid, input));
    CHECK(made.book_ids == std::vector<std::string>{book.id});

    const auto archive_res = send(s.port, http::verb::get, "/api/v1/me/backup", token);
    REQUIRE(archive_res.result_int() == 200);
    const std::string archive_text = archive_res.body();
    CHECK(archive_text.find("Pancakes") != std::string::npos);
    CHECK(archive_text.find(book.id) != std::string::npos);
}
