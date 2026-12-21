// Office spaces: the WOPI editor protocol host.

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

TEST_CASE("native spaces: wopi host serves the editor protocol") {
    native_env env;
    native_stack& s = env.stack;
    std::string& token = env.token;
    for (const auto& [user, password] :
         std::array{std::pair{"wopi-a", "wopi pass 1"}, std::pair{"wopi-b", "wopi pass 2"},
                    std::pair{"wopi-c", "wopi pass 3"}}) {
        REQUIRE(send(s.port, http::verb::post, "/api/v1/auth/register", "",
                     json::serialize(json::object{{"username", user}, {"password", password}}))
                    .result_int() == 201);
    }
    const std::string alice = login_token(s.port, "wopi-a", "wopi pass 1");
    const std::string bob = login_token(s.port, "wopi-b", "wopi pass 2");
    const std::string carol = login_token(s.port, "wopi-c", "wopi pass 3");
    REQUIRE(!alice.empty());
    REQUIRE(!bob.empty());
    REQUIRE(!carol.empty());

    const std::string sid = std::string{
        json::parse(send(s.port, http::verb::post, "/api/v1/spaces", alice,
                         json::serialize(json::object{{"name", "Docs"}, {"kind", "office"}}))
                        .body())
            .as_object()
            .at("id")
            .as_string()};
    REQUIRE(send(s.port, http::verb::post, "/api/v1/grants", alice,
                 json::serialize(json::object{{"space_id", sid},
                                              {"principal_type", "user"},
                                              {"principal", "wopi-b"},
                                              {"role", "viewer"}}))
                .result_int() == 201);
    REQUIRE(send(s.port, http::verb::post, "/api/v1/grants", alice,
                 json::serialize(json::object{{"space_id", sid},
                                              {"principal_type", "user"},
                                              {"principal", "wopi-c"},
                                              {"role", "editor"}}))
                .result_int() == 201);

    const auto as_bytes = [](std::string_view text) {
        return std::vector<std::byte>{reinterpret_cast<const std::byte*>(text.data()),
                                      reinterpret_cast<const std::byte*>(text.data()) +
                                          text.size()};
    };
    const std::string nid = upload_file(s.port, alice, sid, "notes.docx", as_bytes("first draft"));

    const auto mint = [&](const std::string& who) {
        const auto res = send(s.port, http::verb::post, "/api/v1/office/tokens", who,
                              json::serialize(json::object{{"node_id", nid}}));
        REQUIRE(res.result_int() == 200);
        return std::string{json::parse(res.body()).as_object().at("token").as_string()};
    };
    const std::string alice_token = mint(alice);
    const std::string bob_token = mint(bob);
    const std::string carol_token = mint(carol);

    // CheckFileInfo follows the live grant, not the mint-time bit.
    const auto info = json::parse(send(s.port, http::verb::get,
                                       "/wopi/files/" + nid + "?access_token=" + alice_token)
                                      .body())
                          .as_object();
    CHECK(info.at("BaseFileName").as_string() == "notes.docx");
    CHECK(info.at("FileExtension").as_string() == ".docx");
    CHECK(info.at("UserCanWrite").as_bool());
    CHECK(info.at("SupportsLocks").as_bool());
    const auto viewer = json::parse(send(s.port, http::verb::get,
                                         "/wopi/files/" + nid + "?access_token=" + bob_token)
                                        .body())
                            .as_object();
    CHECK_FALSE(viewer.at("UserCanWrite").as_bool());
    CHECK(viewer.at("ReadOnly").as_bool());

    CHECK(send(s.port, http::verb::get, "/wopi/files/" + nid + "?access_token=garbage")
              .result_int() == 401);
    CHECK(send(s.port, http::verb::get, "/wopi/files/" + nid).result_int() == 401);

    // Contents round-trip as bytes with an office content type.
    const auto contents = send(s.port, http::verb::get,
                               "/wopi/files/" + nid + "/contents?access_token=" + alice_token);
    REQUIRE(contents.result_int() == 200);
    CHECK(contents.body() == "first draft");
    CHECK(contents[http::field::content_type] ==
          "application/vnd.openxmlformats-officedocument.wordprocessingml.document");

    // PutFile lands as a new node version on the spec's /contents
    // endpoint (where OnlyOffice and Collabora POST saves).
    const auto put = send_with_headers(
        s.port, http::verb::post, "/wopi/files/" + nid + "/contents?access_token=" + alice_token,
        {{"X-WOPI-Override", "PUT"}}, "second draft");
    REQUIRE(put.result_int() == 200);
    CHECK(!put["X-WOPI-ItemVersion"].empty());
    CHECK(send(s.port, http::verb::get,
               "/wopi/files/" + nid + "/contents?access_token=" + alice_token)
              .body() == "second draft");
    CHECK(json::parse(
              send(s.port, http::verb::get, "/api/v1/nodes/" + nid + "/versions", alice).body())
              .as_array()
              .size() == 2);
    // Viewer tokens are read-only end to end.
    CHECK(send_with_headers(s.port, http::verb::post,
                            "/wopi/files/" + nid + "/contents?access_token=" + bob_token,
                            {{"X-WOPI-Override", "PUT"}}, "nope")
              .result_int() == 403);

    // Locks are cooperative and reject foreign writers.
    CHECK(send_with_headers(s.port, http::verb::post,
                            "/wopi/files/" + nid + "?access_token=" + alice_token,
                            {{"X-WOPI-Override", "LOCK"}, {"X-WOPI-Lock", "lock-1"}})
              .result_int() == 200);
    const auto lock_state = send_with_headers(s.port, http::verb::post,
                                              "/wopi/files/" + nid + "?access_token=" + bob_token,
                                              {{"X-WOPI-Override", "GET_LOCK"}});
    CHECK(lock_state.result_int() == 200);
    CHECK(lock_state["X-WOPI-Lock"] == "lock-1");
    const auto stolen = send_with_headers(s.port, http::verb::post,
                                          "/wopi/files/" + nid + "?access_token=" + carol_token,
                                          {{"X-WOPI-Override", "LOCK"}, {"X-WOPI-Lock", "lock-2"}});
    REQUIRE(stolen.result_int() == 409);
    CHECK(stolen["X-WOPI-Lock"] == "lock-1");
    // A writer cannot save under someone else's lock; the holder can.
    CHECK(send_with_headers(s.port, http::verb::post,
                            "/wopi/files/" + nid + "/contents?access_token=" + carol_token,
                            {{"X-WOPI-Override", "PUT"}}, "snuck in")
              .result_int() == 409);
    CHECK(send_with_headers(s.port, http::verb::post,
                            "/wopi/files/" + nid + "?access_token=" + alice_token,
                            {{"X-WOPI-Override", "PUT"}}, "third draft")
              .result_int() == 200);
    CHECK(send_with_headers(s.port, http::verb::post,
                            "/wopi/files/" + nid + "?access_token=" + alice_token,
                            {{"X-WOPI-Override", "UNLOCK"}, {"X-WOPI-Lock", "wrong"}})
              .result_int() == 409);
    CHECK(send_with_headers(s.port, http::verb::post,
                            "/wopi/files/" + nid + "?access_token=" + alice_token,
                            {{"X-WOPI-Override", "UNLOCK"}, {"X-WOPI-Lock", "lock-1"}})
              .result_int() == 200);
    const auto unlocked = send_with_headers(s.port, http::verb::post,
                                            "/wopi/files/" + nid + "?access_token=" + alice_token,
                                            {{"X-WOPI-Override", "GET_LOCK"}});
    CHECK(unlocked["X-WOPI-Lock"].empty());

    // Minting is membership-gated; editor-info needs the [office] config.
    CHECK(send(s.port, http::verb::post, "/api/v1/office/tokens", token,
               json::serialize(json::object{{"node_id", nid}}))
              .result_int() == 403);
    CHECK(
        send(s.port, http::verb::get, "/api/v1/office/editor-info?ext=docx", alice).result_int() ==
        503);
}
