// Password vault: zero-knowledge storage and master-key rules.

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

TEST_CASE("native spaces: zero-knowledge storage and master rules") {
    native_env env;
    native_stack& s = env.stack;
    std::string& token = env.token;
    REQUIRE(send(s.port, http::verb::post, "/api/v1/auth/register", "",
                 json::serialize(json::object{{"username", "vault"}, {"password", "vault pass 1"}}))
                .result_int() == 201);
    const std::string vid = login_token(s.port, "vault", "vault pass 1");
    REQUIRE(!vid.empty());

    CHECK(send(s.port, http::verb::get, "/api/v1/vault", vid).result_int() == 404);

    // Zero-knowledge: the password never travels, so any payload creates
    // the vault — there is no server-side "must differ from login"
    // rule to satisfy, only the client's own hint. Only ciphertext is
    // stored; the recovery wrap (code-derived key sealing the raw vault
    // key) is more opaque ciphertext as far as the server is concerned.
    REQUIRE(send(s.port, http::verb::post, "/api/v1/vault", vid,
                 json::serialize(json::object{{"name", "My vault"},
                                              {"salt", "aabbccdd"},
                                              {"iterations", 600000},
                                              {"check_blob", "iv:ct"},
                                              {"recovery_salt", "99887766"},
                                              {"recovery_blob", R"({"blob":"cjE=","iv":"cnI="})"}}))
                .result_int() == 201);
    CHECK(
        send(
            s.port, http::verb::post, "/api/v1/vault", vid,
            json::serialize(json::object{
                {"name", "Second"}, {"salt", "eeff"}, {"iterations", 600000}, {"check_blob", "x"}}))
            .result_int() == 409);

    const auto meta = send(s.port, http::verb::get, "/api/v1/vault", vid);
    REQUIRE(meta.result_int() == 200);
    const auto meta_obj = json::parse(meta.body()).as_object();
    CHECK(meta_obj.at("salt").as_string() == "aabbccdd");
    CHECK(meta_obj.at("iterations").as_int64() == 600000);
    CHECK(meta_obj.at("recovery_salt").as_string() == "99887766");
    CHECK(meta_obj.at("recovery_blob").as_string() == R"({"blob":"cjE=","iv":"cnI="})");

    // Items round-trip as opaque blobs; strangers see nothing.
    const auto item = send(s.port, http::verb::post, "/api/v1/vault/items", vid,
                           json::serialize(json::object{{"blob", "YmxvYjE="}, {"iv", "aXZ2"}}));
    REQUIRE(item.result_int() == 201);
    const std::string item_id =
        std::string{json::parse(item.body()).as_object().at("id").as_string()};
    const auto items = send(s.port, http::verb::get, "/api/v1/vault/items", vid);
    REQUIRE(items.result_int() == 200);
    CHECK(json::parse(items.body()).as_array().size() == 1);
    CHECK(send(s.port, http::verb::get, "/api/v1/vault/items", token).result_int() == 200);
    CHECK(json::parse(send(s.port, http::verb::get, "/api/v1/vault/items", token).body())
              .as_array()
              .empty());

    // Folders: sealed names the server never sees, entries assigned to
    // them, rename, and a delete that unfiles its entries.
    const auto folder =
        send(s.port, http::verb::post, "/api/v1/vault/folders", vid,
             json::serialize(json::object{{"name_blob", "TmFtZTE="}, {"name_iv", "Zm92"}}));
    REQUIRE(folder.result_int() == 201);
    const std::string folder_id =
        std::string{json::parse(folder.body()).as_object().at("id").as_string()};
    CHECK(send(s.port, http::verb::post, "/api/v1/vault/folders", token,
               json::serialize(json::object{{"name_blob", "Tg=="}, {"name_iv", "eA=="}}))
              .result_int() == 404); // stranger has no vault
    CHECK(send(s.port, http::verb::put, "/api/v1/vault/folders/" + folder_id, vid,
               json::serialize(json::object{{"name_blob", "UmVuYW1lZA=="}, {"name_iv", "Zm92"}}))
              .result_int() == 200);
    CHECK(send(s.port, http::verb::put, "/api/v1/vault/items/" + item_id, vid,
               json::serialize(
                   json::object{{"blob", "YmxvYjI="}, {"iv", "aXZ2"}, {"folder_id", folder_id}}))
              .result_int() == 200);
    CHECK(send(s.port, http::verb::put, "/api/v1/vault/items/" + item_id, vid,
               json::serialize(json::object{{"blob", "YmxvYjI="},
                                            {"iv", "aXZ2"},
                                            {"folder_id", "00000000-0000-0000-0000-000000000000"}}))
              .result_int() == 400); // folder from another vault
    const auto filed = send(s.port, http::verb::get, "/api/v1/vault/items", vid);
    CHECK(json::parse(filed.body()).as_array().at(0).as_object().at("folder_id").as_string() ==
          folder_id);
    // An item update without folder_id leaves the folder untouched.
    REQUIRE(send(s.port, http::verb::put, "/api/v1/vault/items/" + item_id, vid,
                 json::serialize(json::object{{"blob", "YmxvYjI="}, {"iv", "aXZ2"}}))
                .result_int() == 200);
    CHECK(json::parse(send(s.port, http::verb::get, "/api/v1/vault/items", vid).body())
              .as_array()
              .at(0)
              .as_object()
              .at("folder_id")
              .as_string() == folder_id);
    // Deleting the folder keeps the entry — it becomes unfiled.
    REQUIRE(
        send(s.port, http::verb::delete_, "/api/v1/vault/folders/" + folder_id, vid).result_int() ==
        204);
    CHECK(
        send(s.port, http::verb::delete_, "/api/v1/vault/folders/" + folder_id, vid).result_int() ==
        404);
    CHECK(json::parse(send(s.port, http::verb::get, "/api/v1/vault/items", vid).body())
              .as_array()
              .at(0)
              .as_object()
              .at("folder_id")
              .is_null());

    REQUIRE(send(s.port, http::verb::put, "/api/v1/vault/items/" + item_id, vid,
                 json::serialize(json::object{{"blob", "YmxvYjI="}, {"iv", "aXZ2"}}))
                .result_int() == 200);
    CHECK(send(s.port, http::verb::put, "/api/v1/vault/items/" + item_id, token,
               json::serialize(json::object{{"blob", "eA=="}, {"iv", "aXZ2"}}))
              .result_int() == 404);

    // Rekey swaps KDF params and item blobs atomically, folder names riding the
    // same shot; the request must cover every entry or it stays sealed for good.
    const auto folder2 =
        send(s.port, http::verb::post, "/api/v1/vault/folders", vid,
             json::serialize(json::object{{"name_blob", "Rm9sZDE="}, {"name_iv", "ZnY="}}));
    REQUIRE(folder2.result_int() == 201);
    const std::string folder2_id =
        std::string{json::parse(folder2.body()).as_object().at("id").as_string()};
    REQUIRE(send(s.port, http::verb::post, "/api/v1/vault/rekey", vid,
                 json::serialize(json::object{
                     {"salt", "1122"},
                     {"iterations", 600000},
                     {"check_blob", "new"},
                     {"recovery_salt", "44556677"},
                     {"recovery_blob", R"({"blob":"cjI=","iv":"cnI="})"},
                     {"items", json::array{json::object{
                                   {"id", item_id}, {"blob", "YmxvYjM="}, {"iv", "aXZ3"}}}},
                     {"folders",
                      json::array{json::object{
                          {"id", folder2_id}, {"name_blob", "Rm9sZDI="}, {"name_iv", "ZnYy"}}}}}))
                .result_int() == 200);
    {
        const auto folders_after =
            json::parse(send(s.port, http::verb::get, "/api/v1/vault/folders", vid).body())
                .as_array();
        REQUIRE(folders_after.size() == 1);
        CHECK(folders_after.at(0).as_object().at("id").as_string() == folder2_id);
        CHECK(folders_after.at(0).as_object().at("name_blob").as_string() == "Rm9sZDI=");
    }

    REQUIRE(send(s.port, http::verb::post, "/api/v1/vault/rekey", vid,
                 json::serialize(json::object{
                     {"salt", "1122"},
                     {"iterations", 600000},
                     {"check_blob", "new"},
                     {"recovery_salt", "44556677"},
                     {"recovery_blob", R"({"blob":"cjI=","iv":"cnI="})"},
                     {"items", json::array{json::object{
                                   {"id", item_id}, {"blob", "YmxvYjM="}, {"iv", "aXZ3"}}}}}))
                .result_int() == 200);
    CHECK(json::parse(send(s.port, http::verb::get, "/api/v1/vault", vid).body())
              .as_object()
              .at("salt")
              .as_string() == "1122");
    // The rekey rotated the recovery wrap to the fresh pair (a stale wrap
    // would point at a dead key).
    {
        const auto rotated =
            json::parse(send(s.port, http::verb::get, "/api/v1/vault", vid).body()).as_object();
        CHECK(rotated.at("recovery_salt").as_string() == "44556677");
        CHECK(rotated.at("recovery_blob").as_string() == R"({"blob":"cjI=","iv":"cnI="})");
    }
    // A rekey without recovery fields clears them rather than leaving a
    // wrap that no longer matches any live key.
    REQUIRE(send(s.port, http::verb::post, "/api/v1/vault/rekey", vid,
                 json::serialize(json::object{
                     {"salt", "7788"},
                     {"iterations", 600000},
                     {"check_blob", "n2"},
                     {"items", json::array{json::object{
                                   {"id", item_id}, {"blob", "YmxvYjM="}, {"iv", "aXZ3"}}}}}))
                .result_int() == 200);
    CHECK(json::parse(send(s.port, http::verb::get, "/api/v1/vault", vid).body())
              .as_object()
              .at("recovery_salt")
              .as_string()
              .empty());
    // The KDF floor: a client asking for fewer iterations is clamped up
    // to the 600k default — no account can be talked into a cheap KDF.
    REQUIRE(send(s.port, http::verb::post, "/api/v1/vault/rekey", vid,
                 json::serialize(json::object{
                     {"salt", "aabb"},
                     {"iterations", 100000},
                     {"check_blob", "n3"},
                     {"items", json::array{json::object{
                                   {"id", item_id}, {"blob", "YmxvYjM="}, {"iv", "aXZ3"}}}}}))
                .result_int() == 200);
    CHECK(json::parse(send(s.port, http::verb::get, "/api/v1/vault", vid).body())
              .as_object()
              .at("iterations")
              .as_int64() == 600000);
    const auto rekeyed =
        json::parse(send(s.port, http::verb::get, "/api/v1/vault/items", vid).body()).as_array();
    REQUIRE(rekeyed.size() == 1);
    CHECK(rekeyed.at(0).as_object().at("blob").as_string() == "YmxvYjM=");

    // Coverage: a missed entry would stay sealed under the dead key — refused with
    // rollback, so the OLD password (salt and check_blob untouched) still unlocks.
    REQUIRE(send(s.port, http::verb::post, "/api/v1/vault/rekey", vid,
                 json::serialize(json::object{{"salt", "9999"},
                                              {"iterations", 600000},
                                              {"check_blob", "n4"},
                                              {"items", json::array{}}}))
                .result_int() == 400);
    {
        const auto rolled_back =
            json::parse(send(s.port, http::verb::get, "/api/v1/vault", vid).body()).as_object();
        CHECK(rolled_back.at("salt").as_string() == "aabb");
        CHECK(rolled_back.at("check_blob").as_string() == "n3");
        const auto items_after =
            json::parse(send(s.port, http::verb::get, "/api/v1/vault/items", vid).body())
                .as_array();
        REQUIRE(items_after.size() == 1);
        CHECK(items_after.at(0).as_object().at("blob").as_string() == "YmxvYjM=");
    }

    // The same key with nothing to re-seal is how a recovery code is set up or
    // rotated: KDF params and check blob come back unchanged, so an empty
    // items array is right, not a miss.
    REQUIRE(send(s.port, http::verb::post, "/api/v1/vault/rekey", vid,
                 json::serialize(json::object{{"salt", "aabb"},
                                              {"iterations", 600000},
                                              {"check_blob", "n3"},
                                              {"recovery_salt", "cafe"},
                                              {"recovery_blob", R"({"blob":"cgE=","iv":"cgk="})"},
                                              {"items", json::array{}}}))
                .result_int() == 200);
    {
        const auto after =
            json::parse(send(s.port, http::verb::get, "/api/v1/vault", vid).body()).as_object();
        CHECK(after.at("recovery_salt").as_string() == "cafe");
        CHECK(after.at("recovery_blob").as_string() == R"({"blob":"cgE=","iv":"cgk="})");
        const auto items_after =
            json::parse(send(s.port, http::verb::get, "/api/v1/vault/items", vid).body())
                .as_array();
        REQUIRE(items_after.size() == 1);
        CHECK(items_after.at(0).as_object().at("blob").as_string() == "YmxvYjM=");
    }

    // A rotation padding its list with a repeat of a real id claims as many
    // postings as there are rows while one row goes unre-sealed. A head count
    // would take it; the ids themselves are what must cover the vault.
    const auto second = send(s.port, http::verb::post, "/api/v1/vault/items", vid,
                             json::serialize(json::object{{"blob", "YmxvYjQ="}, {"iv", "aXZ0"}}));
    REQUIRE(second.result_int() == 201);
    const auto again = json::object{{"id", item_id}, {"blob", "YmxvYjM="}, {"iv", "aXZ3"}};
    REQUIRE(send(s.port, http::verb::post, "/api/v1/vault/rekey", vid,
                 json::serialize(json::object{{"salt", "9999"},
                                              {"iterations", 600000},
                                              {"check_blob", "n4"},
                                              {"items", json::array{again, again}}}))
                .result_int() == 400);
    CHECK(json::parse(send(s.port, http::verb::get, "/api/v1/vault", vid).body())
              .as_object()
              .at("salt")
              .as_string() == "aabb");

    REQUIRE(send(s.port, http::verb::delete_, "/api/v1/vault/items/" + item_id, vid).result_int() ==
            204);
    REQUIRE(send(s.port, http::verb::delete_, "/api/v1/vault", vid).result_int() == 204);
    CHECK(send(s.port, http::verb::get, "/api/v1/vault", vid).result_int() == 404);
}
