// Contacts spaces: cards, account links and search.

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

TEST_CASE("native spaces: cards, account links and search") {
    native_env env;
    native_stack& s = env.stack;
    std::string& token = env.token;
    const auto created =
        send(s.port, http::verb::post, "/api/v1/spaces", token,
             json::serialize(json::object{{"name", "Folks"}, {"kind", "contacts"}}));
    REQUIRE(created.result_int() == 201);
    const std::string sid =
        std::string{json::parse(created.body()).as_object().at("id").as_string()};

    // Minimal: just a name.
    const auto minimal = send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/contacts",
                              token, json::serialize(json::object{{"name", "Zoe Azure"}}));
    REQUIRE(minimal.result_int() == 201);
    const auto minimal_obj = json::parse(minimal.body()).as_object();
    CHECK(minimal_obj.at("name").as_string() == "Zoe Azure");
    CHECK(minimal_obj.at("linked").is_null());
    CHECK(minimal_obj.at("can_edit").as_bool() == true);

    // Full card with emails and phones.
    const auto full = send(
        s.port, http::verb::post, "/api/v1/spaces/" + sid + "/contacts", token,
        json::serialize(json::object{{"name", "Bob Castor"},
                                     {"organization", "Castor Baking"},
                                     {"emails", json::array{"bob@castor.example", "b@c.example"}},
                                     {"phones", json::array{"+1 555 0100"}},
                                     {"address", "12 Flour St"},
                                     {"birthday", "May 5"},
                                     {"notes", "prefers email"}}));
    REQUIRE(full.result_int() == 201);
    const auto full_obj = json::parse(full.body()).as_object();
    const std::string full_id = std::string{full_obj.at("id").as_string()};
    const auto& emails = full_obj.at("emails").as_array();
    REQUIRE(emails.size() == 2);
    CHECK(emails.at(0).as_string() == "bob@castor.example");

    // Listing sorts by name; q filters across name/organization/emails.
    const auto listed =
        json::parse(
            send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/contacts", token).body())
            .as_array();
    REQUIRE(listed.size() == 2);
    CHECK(listed.at(0).as_object().at("name").as_string() == "Bob Castor");
    const auto found = json::parse(
        send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/contacts?q=castor", token)
            .body());
    CHECK(found.as_array().size() == 1);
    CHECK(found.as_array().at(0).as_object().at("id").as_string() == full_id);

    // The creator's own account links up and reports the bare username.
    const auto me =
        json::parse(send(s.port, http::verb::get, "/api/v1/me", token).body()).as_object();
    const std::string my_id = std::string{me.at("id").as_string()};
    const auto linked =
        send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/contacts", token,
             json::serialize(json::object{{"name", "Ana Link"}, {"linked_user_id", my_id}}));
    REQUIRE(linked.result_int() == 201);
    const auto linked_obj = json::parse(linked.body()).as_object();
    CHECK(linked_obj.at("linked").as_object().at("handle").as_string() == "ana");
    CHECK(linked_obj.at("linked").as_object().at("presence").is_string());

    // An unknown account id is rejected; unlinking survives.
    CHECK(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/contacts", token,
               json::serialize(json::object{
                   {"name", "Ghost"}, {"linked_user_id", "00000000-0000-0000-0000-000000000000"}}))
              .result_int() == 400);
    const auto unlinked =
        send(s.port, http::verb::put,
             "/api/v1/spaces/" + sid + "/contacts/" + std::string{linked_obj.at("id").as_string()},
             token, json::serialize(json::object{{"name", "Ana Link"}}));
    REQUIRE(unlinked.result_int() == 200);
    CHECK(json::parse(unlinked.body()).as_object().at("linked").is_null());

    // Editor rights: full edit and delete; viewer grants only read.
    const auto updated =
        send(s.port, http::verb::put, "/api/v1/spaces/" + sid + "/contacts/" + full_id, token,
             json::serialize(json::object{{"name", "Bob Castor II"},
                                          {"emails", json::array{"bob2@castor.example"}}}));
    REQUIRE(updated.result_int() == 200);
    CHECK(json::parse(updated.body()).as_object().at("name").as_string() == "Bob Castor II");
    REQUIRE(send(s.port, http::verb::post, "/api/v1/auth/register", "",
                 json::serialize(json::object{{"username", "gil"}, {"password", "native pass 3"}}))
                .result_int() == 201);
    const std::string gil = login_token(s.port, "gil", "native pass 3");
    REQUIRE(!gil.empty());
    REQUIRE(send(s.port, http::verb::post, "/api/v1/grants", token,
                 json::serialize(json::object{{"space_id", sid},
                                              {"principal_type", "user"},
                                              {"principal", "gil"},
                                              {"role", "viewer"}}))
                .result_int() == 201);
    CHECK(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/contacts", gil,
               json::serialize(json::object{{"name", "Nope"}}))
              .result_int() == 403);
    CHECK(send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/contacts/" + full_id, gil)
              .result_int() == 200);
    REQUIRE(
        send(s.port, http::verb::delete_, "/api/v1/spaces/" + sid + "/contacts/" + full_id, token)
            .result_int() == 204);
    CHECK(send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/contacts/" + full_id, token)
              .result_int() == 404);
}
