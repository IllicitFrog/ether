#include <boost/json.hpp>
#include <catch2/catch_test_macros.hpp>

#include <ether/http/problem.hpp>

namespace {

namespace http = ether::http;
namespace json = boost::json;

} // namespace

TEST_CASE("problem responses carry the RFC 9457 shape") {
    const auto res = http::make_problem(http::status::unprocessable_entity, "Oops", "went wrong");
    REQUIRE(res.result_int() == 422);
    CHECK(res[http::field::content_type] == "application/problem+json");
    const auto body = json::parse(res.body()).as_object();
    CHECK(body.at("title").as_string() == "Oops");
    CHECK(body.at("detail").as_string() == "went wrong");
    CHECK(body.at("status").as_int64() == 422);
    CHECK(body.at("type").as_string() == "about:blank");
}

TEST_CASE("problems without detail omit the field") {
    const auto res = http::make_problem(http::status::not_found, "Not Found");
    const auto body = json::parse(res.body()).as_object();
    CHECK_FALSE(body.contains("detail"));
}

TEST_CASE("http_error is rendered with its custom type") {
    const http::http_error err{http::status::forbidden, "Forbidden", "no way", "https://x/y"};
    const auto res = http::make_problem(err);
    const auto body = json::parse(res.body()).as_object();
    CHECK(body.at("type").as_string() == "https://x/y");
    CHECK(body.at("detail").as_string() == "no way");
}
