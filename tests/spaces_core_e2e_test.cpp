// Files-kind core: grants/groups, the closed space-kind set, trash,
// node rename/move rules, share cleanup on space delete and the
// chunk-route security rules.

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

} // namespace

TEST_CASE("native spaces: deleting a group drops its grants, not the spaces") {
    native_env env;
    native_stack& s = env.stack;
    std::string& token = env.token;
    REQUIRE(send(s.port, http::verb::post, "/api/v1/auth/register", "",
                 json::serialize(json::object{{"username", "gil"}, {"password", "native pass 3"}}))
                .result_int() == 201);
    const std::string gil = login_token(s.port, "gil", "native pass 3");
    REQUIRE(!gil.empty());
    const std::string gid =
        std::string{json::parse(send(s.port, http::verb::post, "/api/v1/groups", token,
                                     json::serialize(json::object{{"name", "Pals"}}))
                                    .body())
                        .as_object()
                        .at("id")
                        .as_string()};
    REQUIRE(send(s.port, http::verb::post, "/api/v1/groups/" + gid + "/members", token,
                 json::serialize(json::object{{"username", "gil"}}))
                .result_int() == 201);
    const std::string sid = std::string{
        json::parse(send(s.port, http::verb::post, "/api/v1/spaces", token,
                         json::serialize(json::object{{"name", "Grouped"}, {"kind", "files"}}))
                        .body())
            .as_object()
            .at("id")
            .as_string()};
    REQUIRE(send(s.port, http::verb::post, "/api/v1/grants", token,
                 json::serialize(json::object{{"space_id", sid},
                                              {"principal_type", "group"},
                                              {"principal", gid},
                                              {"role", "viewer"}}))
                .result_int() == 201);
    REQUIRE(json::parse(send(s.port, http::verb::get, "/api/v1/shared-with-me", gil).body())
                .as_array()
                .size() == 1);
    // The owner's own listing files the space under the group.
    const auto filed = json::parse(send(s.port, http::verb::get, "/api/v1/spaces", token).body())
                           .as_array()
                           .at(0)
                           .as_object()
                           .at("groups")
                           .as_array();
    REQUIRE(filed.size() == 1);
    CHECK(filed.at(0).as_string() == "Pals");
    // Deleting the group removes its grants; the space itself survives.
    REQUIRE(send(s.port, http::verb::delete_, "/api/v1/groups/" + gid, token).result_int() == 204);
    CHECK(json::parse(send(s.port, http::verb::get, "/api/v1/shared-with-me", gil).body())
              .as_array()
              .empty());
    // ...and the space files back into the owner's own list.
    CHECK(json::parse(send(s.port, http::verb::get, "/api/v1/spaces", token).body())
              .as_array()
              .at(0)
              .as_object()
              .at("groups")
              .as_array()
              .empty());
    const auto grants =
        json::parse(
            send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/grants", token).body())
            .as_array();
    CHECK(grants.empty());
    CHECK(send(s.port, http::verb::get, "/api/v1/spaces/" + sid, token).result_int() == 200);
}

TEST_CASE("native spaces: space kinds are a closed native set") {
    native_env env;
    native_stack& s = env.stack;
    std::string& token = env.token;
    for (const char* kind :
         {"files", "gallery", "board", "calendar", "recipe", "office", "contacts"}) {
        CAPTURE(kind);
        REQUIRE(send(s.port, http::verb::post, "/api/v1/spaces", token,
                     json::serialize(json::object{{"name", "Ok"}, {"kind", kind}}))
                    .result_int() == 201);
    }
    CHECK(send(s.port, http::verb::post, "/api/v1/spaces", token,
               json::serialize(json::object{{"name", "Nope"}, {"kind", "recipes"}}))
              .result_int() == 400);

    // Owners can rename a space; grantees and strangers cannot.
    const std::string sid =
        std::string{json::parse(send(s.port, http::verb::get, "/api/v1/spaces", token).body())
                        .as_array()
                        .at(0)
                        .as_object()
                        .at("id")
                        .as_string()};
    const auto renamed = send(s.port, http::verb::patch, "/api/v1/spaces/" + sid, token,
                              json::serialize(json::object{{"name", "Renamed"}}));
    REQUIRE(renamed.result_int() == 200);
    CHECK(json::parse(renamed.body()).as_object().at("name").as_string() == "Renamed");
    CHECK(send(s.port, http::verb::patch, "/api/v1/spaces/" + sid, token,
               json::serialize(json::object{{"name", "bad/name"}}))
              .result_int() == 400);
}

TEST_CASE("native spaces: bulk purge and restore") {
    native_env env;
    native_stack& s = env.stack;
    std::string& token = env.token;
    const auto made = send(s.port, http::verb::post, "/api/v1/spaces", token,
                           json::serialize(json::object{{"name", "bulk-trash"}}));
    REQUIRE(made.result_int() == 201);
    const std::string sid = std::string{json::parse(made.body()).as_object().at("id").as_string()};
    const auto upload = [&](const char* name) {
        return upload_file(s.port, token, sid, name, std::vector<std::byte>(32, std::byte{'y'}));
    };
    const std::string f1 = upload("f1.bin");
    const std::string f2 = upload("f2.bin");
    const std::string f3 = upload("f3.bin");
    constexpr const char* kMissing = "00000000-0000-0000-0000-000000000000";
    const auto trash = [&](const std::string& id) {
        return send(s.port, http::verb::delete_, "/api/v1/nodes/" + id, token);
    };
    const auto trash_count = [&]() {
        return json::parse(send(s.port, http::verb::get, "/api/v1/trash", token).body())
            .as_array()
            .size();
    };

    REQUIRE(trash(f1).result_int() == 204);
    REQUIRE(trash(f2).result_int() == 204);
    CHECK(trash_count() == 2);

    // Malformed requests are refused whole.
    CHECK(send(s.port, http::verb::post, "/api/v1/trash/purge", token,
               json::serialize(json::object{{"ids", json::array{}}}))
              .result_int() == 400);
    CHECK(send(s.port, http::verb::post, "/api/v1/trash/purge", token,
               json::serialize(json::object{{"ids", "f1"}}))
              .result_int() == 400);

    // Bulk restore skips the bad id and reports it; f1 comes back to root.
    const auto restored = send(s.port, http::verb::post, "/api/v1/trash/restore", token,
                               json::serialize(json::object{{"ids", json::array{f1, kMissing}}}));
    REQUIRE(restored.result_int() == 200);
    const auto restore_body = json::parse(restored.body()).as_object();
    CHECK(restore_body.at("restored").as_int64() == 1);
    REQUIRE(restore_body.at("failed").as_array().size() == 1);
    CHECK(restore_body.at("failed").as_array().at(0).as_object().at("id").as_string() == kMissing);
    CHECK(trash_count() == 1);
    const auto root_rows =
        json::parse(
            send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/nodes?parent_id=root", token)
                .body())
            .as_array();
    bool f1_back = false;
    for (const auto& row : root_rows) {
        if (row.as_object().at("id").as_string() == f1)
            f1_back = true;
    }
    CHECK(f1_back);

    // Bulk purge takes the live ids and the trash, collects the dead one.
    REQUIRE(trash(f1).result_int() == 204);
    REQUIRE(trash(f3).result_int() == 204);
    const auto purged =
        send(s.port, http::verb::post, "/api/v1/trash/purge", token,
             json::serialize(json::object{{"ids", json::array{f1, f2, f3, kMissing}}}));
    REQUIRE(purged.result_int() == 200);
    const auto purge_body = json::parse(purged.body()).as_object();
    CHECK(purge_body.at("purged").as_int64() == 3);
    REQUIRE(purge_body.at("failed").as_array().size() == 1);
    CHECK(purge_body.at("failed").as_array().at(0).as_object().at("id").as_string() == kMissing);
    CHECK(trash_count() == 0);
    // Gone means gone: the purged file's node is not found any more.
    CHECK(send(s.port, http::verb::get, "/api/v1/nodes/" + f2, token).result_int() == 404);
}

TEST_CASE("native spaces: rename, move and empty PATCH rules") {
    native_env env;
    native_stack& s = env.stack;
    std::string& token = env.token;
    const auto made = send(s.port, http::verb::post, "/api/v1/spaces", token,
                           json::serialize(json::object{{"name", "patched"}}));
    REQUIRE(made.result_int() == 201);
    const std::string sid = std::string{json::parse(made.body()).as_object().at("id").as_string()};
    const std::string nid =
        upload_file(s.port, token, sid, "a.bin", std::vector<std::byte>(64, std::byte{'x'}));
    const auto dir = send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/nodes", token,
                          json::serialize(json::object{{"name", "d"}, {"kind", "dir"}}));
    REQUIRE(dir.result_int() == 201);
    const std::string dir_id =
        std::string{json::parse(dir.body()).as_object().at("id").as_string()};

    const auto renamed = send(s.port, http::verb::patch, "/api/v1/nodes/" + nid, token,
                              json::serialize(json::object{{"name", "b.bin"}}));
    REQUIRE(renamed.result_int() == 200);
    CHECK(json::parse(renamed.body()).as_object().at("name").as_string() == "b.bin");
    CHECK(send(s.port, http::verb::patch, "/api/v1/nodes/" + nid, token,
               json::serialize(json::object{{"name", "bad/name"}}))
              .result_int() == 400);

    const auto moved = send(s.port, http::verb::patch, "/api/v1/nodes/" + nid, token,
                            json::serialize(json::object{{"parent_id", dir_id}}));
    REQUIRE(moved.result_int() == 200);
    CHECK(json::parse(moved.body()).as_object().at("parent_id").as_string() == dir_id);
    const auto rooted = send(s.port, http::verb::patch, "/api/v1/nodes/" + nid, token,
                             json::serialize(json::object{{"parent_id", nullptr}}));
    REQUIRE(rooted.result_int() == 200);
    CHECK(json::parse(rooted.body()).as_object().at("parent_id").is_null());

    // Nothing to change is a client error, not an empty node JSON.
    CHECK(send(s.port, http::verb::patch, "/api/v1/nodes/" + nid, token,
               json::serialize(json::object{}))
              .result_int() == 400);
    CHECK(send(s.port, http::verb::patch, "/api/v1/nodes/" + nid, "",
               json::serialize(json::object{{"name", "steal"}}))
              .result_int() == 401);
}

TEST_CASE("native spaces: deleting a shared space clears it from shares") {
    native_env env;
    native_stack& s = env.stack;
    REQUIRE(send(s.port, http::verb::post, "/api/v1/auth/register", "",
                 json::serialize(json::object{{"username", "del-a"}, {"password", "del pass 1"}}))
                .result_int() == 201);
    REQUIRE(send(s.port, http::verb::post, "/api/v1/auth/register", "",
                 json::serialize(json::object{{"username", "del-b"}, {"password", "del pass 2"}}))
                .result_int() == 201);
    const std::string alice = login_token(s.port, "del-a", "del pass 1");
    const std::string bob = login_token(s.port, "del-b", "del pass 2");
    const std::string sid = std::string{
        json::parse(send(s.port, http::verb::post, "/api/v1/spaces", alice,
                         json::serialize(json::object{{"name", "Doomed"}, {"kind", "files"}}))
                        .body())
            .as_object()
            .at("id")
            .as_string()};
    REQUIRE(send(s.port, http::verb::post, "/api/v1/grants", alice,
                 json::serialize(json::object{{"space_id", sid},
                                              {"principal_type", "user"},
                                              {"principal", "del-b"},
                                              {"role", "viewer"}}))
                .result_int() == 201);
    const auto shared = [&] {
        return json::parse(send(s.port, http::verb::get, "/api/v1/shared-with-me", bob).body())
            .as_array()
            .size();
    };
    REQUIRE(shared() == 1);
    REQUIRE(send(s.port, http::verb::delete_, "/api/v1/spaces/" + sid, alice).result_int() == 204);
    // The grantee's shared list drops it and a notification explains why.
    CHECK(shared() == 0);
    const auto notes =
        json::parse(send(s.port, http::verb::get, "/api/v1/notifications", bob).body()).as_array();
    bool saw_deleted_note = false;
    for (const auto& note : notes) {
        const auto& obj = note.as_object();
        if (obj.at("kind").as_string() == "space" &&
            obj.at("title").as_string().find("deleted") != std::string::npos) {
            saw_deleted_note = true;
        }
    }
    CHECK(saw_deleted_note);
}

TEST_CASE("native spaces: chunk reads and probes are access-scoped") {
    native_env env;
    native_stack& s = env.stack;
    for (const auto& [user, password] :
         std::array{std::pair{"chunk-a", "chunk pass 1"}, std::pair{"chunk-b", "chunk pass 2"},
                    std::pair{"chunk-c", "chunk pass 3"}}) {
        REQUIRE(send(s.port, http::verb::post, "/api/v1/auth/register", "",
                     json::serialize(json::object{{"username", user}, {"password", password}}))
                    .result_int() == 201);
    }
    const std::string owner = login_token(s.port, "chunk-a", "chunk pass 1");
    const std::string other = login_token(s.port, "chunk-b", "chunk pass 2");
    const std::string mate = login_token(s.port, "chunk-c", "chunk pass 3");
    REQUIRE(!owner.empty());
    REQUIRE(!other.empty());
    REQUIRE(!mate.empty());
    const std::string sid = std::string{
        json::parse(send(s.port, http::verb::post, "/api/v1/spaces", owner,
                         json::serialize(json::object{{"name", "Chunky"}, {"kind", "files"}}))
                        .body())
            .as_object()
            .at("id")
            .as_string()};
    const std::string hash = std::string{
        json::parse(send(s.port, http::verb::post, "/api/v1/chunks", owner, "ether").body())
            .as_object()
            .at("hash")
            .as_string()};
    REQUIRE(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/nodes", owner,
                 json::serialize(json::object{
                     {"name", "secret.txt"},
                     {"kind", "file"},
                     {"size", 5},
                     {"chunks",
                      json::array{json::object{{"hash", hash}, {"size", 5}, {"offset", 0}}}}}))
                .result_int() == 201);
    // Reads ride the same gate as the HEAD probe: the owner pulls their
    // chunk's bytes, a stranger gets a clean miss.
    {
        const auto got = send(s.port, http::verb::get, "/api/v1/chunks/" + hash, owner);
        CHECK(got.result_int() == 200);
        CHECK(got.body() == "ether");
    }
    CHECK(send(s.port, http::verb::get, "/api/v1/chunks/" + hash, other).result_int() == 404);
    // HEAD: the owner probes their chunk, a stranger learns nothing, and
    // a granted viewer may probe (sync clients skip re-uploads they can
    // already read).
    CHECK(send(s.port, http::verb::head, "/api/v1/chunks/" + hash, owner).result_int() == 200);
    CHECK(send(s.port, http::verb::head, "/api/v1/chunks/" + hash, other).result_int() == 404);
    REQUIRE(send(s.port, http::verb::post, "/api/v1/grants", owner,
                 json::serialize(json::object{{"space_id", sid},
                                              {"principal_type", "user"},
                                              {"principal", "chunk-c"},
                                              {"role", "viewer"}}))
                .result_int() == 201);
    CHECK(send(s.port, http::verb::head, "/api/v1/chunks/" + hash, mate).result_int() == 200);
    // The grant opens the byte path too — the cross-federation relay pulls
    // chunk bytes through exactly this gate on the origin.
    {
        const auto got = send(s.port, http::verb::get, "/api/v1/chunks/" + hash, mate);
        CHECK(got.result_int() == 200);
        CHECK(got.body() == "ether");
    }
    // An unknown hash stays a clean miss for everyone.
    CHECK(send(s.port, http::verb::head, "/api/v1/chunks/deadbeef", owner).result_int() == 404);
    CHECK(send(s.port, http::verb::get, "/api/v1/chunks/deadbeef", owner).result_int() == 404);
}

TEST_CASE("native spaces: commits demand chunk possession") {
    native_env env;
    native_stack& s = env.stack;
    REQUIRE(send(s.port, http::verb::post, "/api/v1/auth/register", "",
                 json::serialize(json::object{{"username", "poss-a"}, {"password", "poss pass 1"}}))
                .result_int() == 201);
    REQUIRE(send(s.port, http::verb::post, "/api/v1/auth/register", "",
                 json::serialize(json::object{{"username", "poss-b"}, {"password", "poss pass 2"}}))
                .result_int() == 201);
    const std::string owner = login_token(s.port, "poss-a", "poss pass 1");
    const std::string stranger = login_token(s.port, "poss-b", "poss pass 2");
    REQUIRE(!owner.empty());
    REQUIRE(!stranger.empty());
    const std::string sid = std::string{
        json::parse(send(s.port, http::verb::post, "/api/v1/spaces", owner,
                         json::serialize(json::object{{"name", "Mine"}, {"kind", "files"}}))
                        .body())
            .as_object()
            .at("id")
            .as_string()};
    const std::string stranger_sid = std::string{
        json::parse(send(s.port, http::verb::post, "/api/v1/spaces", stranger,
                         json::serialize(json::object{{"name", "Theirs"}, {"kind", "files"}}))
                        .body())
            .as_object()
            .at("id")
            .as_string()};
    const auto commit_body = [&](const std::string& hash) {
        return json::serialize(json::object{
            {"name", "content.txt"},
            {"kind", "file"},
            {"size", 5},
            {"chunks", json::array{json::object{{"hash", hash}, {"size", 5}, {"offset", 0}}}}});
    };

    // The owner stages the bytes and commits them.
    const std::string hash = std::string{
        json::parse(send(s.port, http::verb::post, "/api/v1/chunks", owner, "ether").body())
            .as_object()
            .at("hash")
            .as_string()};
    REQUIRE(
        send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/nodes", owner, commit_body(hash))
            .result_int() == 201);

    // A stranger who merely learned the hash cannot reference it — the
    // commit would hand their readers a window into foreign content.
    CHECK(send(s.port, http::verb::post, "/api/v1/spaces/" + stranger_sid + "/nodes", stranger,
               commit_body(hash))
              .result_int() == 412);

    // The restore manifest is gated the same way, before any chunk fetch.
    const auto restore = send(
        s.port, http::verb::post, "/api/v1/me/backup/restore", stranger,
        json::serialize(json::object{
            {"size", 5},
            {"chunks", json::array{json::object{{"hash", hash}, {"size", 5}, {"offset", 0}}}}}));
    REQUIRE(restore.result_int() == 400);
    CHECK(std::string{json::parse(restore.body()).as_object().at("detail").as_string()}.find(
              "does not hold") != std::string::npos);

    // Ingesting the same bytes makes the chunk the stranger's own (BLAKE3 is
    // content-addressed): the commit now passes in their own space.
    REQUIRE(send(s.port, http::verb::post, "/api/v1/chunks", stranger, "ether").result_int() ==
            200);
    CHECK(send(s.port, http::verb::post, "/api/v1/spaces/" + stranger_sid + "/nodes", stranger,
               commit_body(hash))
              .result_int() == 201);
}

TEST_CASE("native spaces: staging keeps every chunk of a large file") {
    native_env env;
    native_stack& s = env.stack;
    REQUIRE(send(s.port, http::verb::post, "/api/v1/auth/register", "",
                 json::serialize(json::object{{"username", "wide"}, {"password", "wide pass 1"}}))
                .result_int() == 201);
    const std::string owner = login_token(s.port, "wide", "wide pass 1");
    REQUIRE(!owner.empty());
    const std::string sid = std::string{
        json::parse(send(s.port, http::verb::post, "/api/v1/spaces", owner,
                         json::serialize(json::object{{"name", "Wide"}, {"kind", "files"}}))
                        .body())
            .as_object()
            .at("id")
            .as_string()};

    // A large file is many chunks staged before its one commit. The possession
    // record must keep all of them: a recent-only window failed the commit
    // with a 412 that re-uploading could never repair.
    constexpr int kChunks = 600;
    json::array chunks;
    std::uint64_t offset = 0;
    for (int i = 0; i < kChunks; i += 1) {
        const std::string plain = "wide chunk " + std::to_string(i);
        const std::string hash = std::string{
            json::parse(send(s.port, http::verb::post, "/api/v1/chunks", owner, plain).body())
                .as_object()
                .at("hash")
                .as_string()};
        chunks.emplace_back(json::object{
            {"hash", hash}, {"size", static_cast<std::int64_t>(plain.size())}, {"offset", offset}});
        offset += plain.size();
    }
    const auto committed =
        send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/nodes", owner,
             json::serialize(json::object{{"name", "big.bin"},
                                          {"kind", "file"},
                                          {"size", static_cast<std::int64_t>(offset)},
                                          {"chunks", std::move(chunks)}}));
    CHECK(committed.result_int() == 201);
}
