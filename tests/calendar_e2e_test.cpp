// Calendar spaces: events and date polls with voting.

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

TEST_CASE("native spaces: events and date polls with voting") {
    native_env env;
    native_stack& s = env.stack;
    std::string& token = env.token;
    const auto created =
        send(s.port, http::verb::post, "/api/v1/spaces", token,
             json::serialize(json::object{{"name", "Team calendar"}, {"kind", "calendar"}}));
    REQUIRE(created.result_int() == 201);
    const std::string sid =
        std::string{json::parse(created.body()).as_object().at("id").as_string()};

    // Events: create, list, validate bad dates, delete by author.
    const auto ev =
        send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/calendar/events", token,
             json::serialize(json::object{
                 {"title", "Standup"}, {"starts_at", "2026-12-24T09:00:00Z"}, {"all_day", false}}));
    REQUIRE(ev.result_int() == 201);
    const auto ev_obj = json::parse(ev.body()).as_object();
    CHECK(ev_obj.at("starts_at").as_string().find("2026-12-24") == 0);
    CHECK(ev_obj.at("can_delete").as_bool());
    const std::string ev_id = std::string{ev_obj.at("id").as_string()};

    CHECK(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/calendar/events", token,
               json::serialize(json::object{{"title", "Bad"}, {"starts_at", "not a date"}}))
              .result_int() == 400);
    CHECK(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/calendar/events", token,
               json::serialize(json::object{{"title", ""}, {"starts_at", "2026-12-24"}}))
              .result_int() == 400);

    // Ranges: a same-day time window and a multi-day span both round-trip;
    // an end before the start is refused.
    const auto window =
        send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/calendar/events", token,
             json::serialize(json::object{{"title", "Workshop"},
                                          {"starts_at", "2026-12-24T09:00:00Z"},
                                          {"ends_at", "2026-12-24T12:00:00Z"}}));
    REQUIRE(window.result_int() == 201);
    CHECK(json::parse(window.body()).as_object().at("ends_at").as_string().find("2026-12-24") !=
          std::string::npos);
    const auto spanning =
        send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/calendar/events", token,
             json::serialize(json::object{{"title", "Offsite"},
                                          {"starts_at", "2027-01-04T00:00:00Z"},
                                          {"ends_at", "2027-01-06T00:00:00Z"},
                                          {"all_day", true}}));
    REQUIRE(spanning.result_int() == 201);
    CHECK(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/calendar/events", token,
               json::serialize(json::object{{"title", "Backwards"},
                                            {"starts_at", "2026-12-24T12:00:00Z"},
                                            {"ends_at", "2026-12-24T09:00:00Z"}}))
              .result_int() == 400);

    const auto listed =
        send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/calendar/events", token);
    REQUIRE(listed.result_int() == 200);
    CHECK(json::parse(listed.body()).as_array().size() == 3);

    // A second user with a viewer grant can see events but not create them.
    REQUIRE(send(s.port, http::verb::post, "/api/v1/auth/register", "",
                 json::serialize(json::object{{"username", "pat"}, {"password", "native pass 3"}}))
                .result_int() == 201);
    const std::string pat = login_token(s.port, "pat", "native pass 3");
    REQUIRE(!pat.empty());
    REQUIRE(send(s.port, http::verb::post, "/api/v1/grants", token,
                 json::serialize(json::object{{"space_id", sid},
                                              {"principal_type", "user"},
                                              {"principal", "pat"},
                                              {"role", "viewer"}}))
                .result_int() == 201);
    CHECK(send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/calendar/events", pat)
              .result_int() == 200);
    CHECK(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/calendar/events", pat,
               json::serialize(
                   json::object{{"title", "Nope"}, {"starts_at", "2026-12-25T10:00:00Z"}}))
              .result_int() == 403);

    // Date polls: create with options, viewers can vote, voting replaces.
    const auto poll =
        send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/calendar/polls", token,
             json::serialize(json::object{{"question", "Team dinner"},
                                          {"dates", json::array{"2026-12-26", "2026-12-27"}}}));
    REQUIRE(poll.result_int() == 201);
    const auto poll_obj = json::parse(poll.body()).as_object();
    const std::string poll_id = std::string{poll_obj.at("id").as_string()};
    REQUIRE(poll_obj.at("options").as_array().size() == 2);
    const std::string opt_a =
        std::string{poll_obj.at("options").as_array().at(0).as_object().at("id").as_string()};
    const std::string opt_b =
        std::string{poll_obj.at("options").as_array().at(1).as_object().at("id").as_string()};

    // Viewer (not author) votes — the point of polls.
    REQUIRE(send(s.port, http::verb::post,
                 "/api/v1/spaces/" + sid + "/calendar/polls/" + poll_id + "/votes", pat,
                 json::serialize(json::object{{"option_ids", json::array{opt_a}}}))
                .result_int() == 204);
    // Voting again replaces the previous selection.
    REQUIRE(send(s.port, http::verb::post,
                 "/api/v1/spaces/" + sid + "/calendar/polls/" + poll_id + "/votes", pat,
                 json::serialize(json::object{{"option_ids", json::array{opt_b}}}))
                .result_int() == 204);
    REQUIRE(send(s.port, http::verb::post,
                 "/api/v1/spaces/" + sid + "/calendar/polls/" + poll_id + "/votes", token,
                 json::serialize(json::object{{"option_ids", json::array{opt_b}}}))
                .result_int() == 204);

    const auto polls =
        send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/calendar/polls", pat);
    REQUIRE(polls.result_int() == 200);
    const auto fetched = json::parse(polls.body()).as_array().at(0).as_object();
    CHECK(fetched.at("closed").as_bool() == false);
    CHECK(!fetched.at("can_delete").as_bool()); // pat is not the author
    const auto& opts = fetched.at("options").as_array();
    CHECK(opts.at(0).as_object().at("voters").as_array().empty());
    CHECK(opts.at(1).as_object().at("voters").as_array().size() == 2);

    // Closing stops voting; author (or owner) can close and delete.
    REQUIRE(send(s.port, http::verb::patch, "/api/v1/spaces/" + sid + "/calendar/polls/" + poll_id,
                 token, json::serialize(json::object{{"closed", true}}))
                .result_int() == 200);
    CHECK(send(s.port, http::verb::post,
               "/api/v1/spaces/" + sid + "/calendar/polls/" + poll_id + "/votes", pat,
               json::serialize(json::object{{"option_ids", json::array{opt_a}}}))
              .result_int() == 409);
    CHECK(send(s.port, http::verb::patch, "/api/v1/spaces/" + sid + "/calendar/polls/" + poll_id,
               pat, json::serialize(json::object{{"closed", false}}))
              .result_int() == 404); // not author/owner: nothing updated

    CHECK(send(s.port, http::verb::delete_, "/api/v1/spaces/" + sid + "/calendar/events/" + ev_id,
               pat)
              .result_int() == 404);
    CHECK(send(s.port, http::verb::delete_, "/api/v1/spaces/" + sid + "/calendar/events/" + ev_id,
               token)
              .result_int() == 204);
    CHECK(send(s.port, http::verb::delete_, "/api/v1/spaces/" + sid + "/calendar/polls/" + poll_id,
               token)
              .result_int() == 204);
    CHECK(json::parse(
              send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/calendar/polls", token)
                  .body())
              .as_array()
              .empty());
}
