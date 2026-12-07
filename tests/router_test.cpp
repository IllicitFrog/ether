#include <boost/json.hpp>
#include <catch2/catch_test_macros.hpp>
#include <string>

#include <ether/http/json.hpp>
#include <ether/http/problem.hpp>
#include <ether/http/router.hpp>

#include "support.hpp"

namespace {

namespace http = ether::http;
namespace json = boost::json;

http::request make_request(http::verb method, std::string target) {
    return http::request{method, std::move(target), 11};
}

http::router make_router_with_ping() {
    http::router router;
    router.add(http::verb::get, "/ping",
               [](const http::request&,
                  const http::router::params&) -> http::net::awaitable<http::response> {
                   co_return http::make_json(http::status::ok, json::object{{"pong", true}});
               });
    return router;
}

} // namespace

TEST_CASE("matches literal routes") {
    auto router = make_router_with_ping();
    const auto res = ether::test::run(router.dispatch(make_request(http::verb::get, "/ping")));
    REQUIRE(res.result_int() == 200);
    CHECK(json::parse(res.body()).as_object().at("pong").as_bool());
}

TEST_CASE("captures path parameters") {
    http::router router;
    static std::string sid;
    static std::string nid;
    router.add(http::verb::get, "/spaces/{sid}/nodes/{nid}",
               [](const http::request&,
                  const http::router::params& params) -> http::net::awaitable<http::response> {
                   sid = params.at("sid");
                   nid = params.at("nid");
                   co_return http::make_json(http::status::ok, json::object{});
               });
    const auto res =
        ether::test::run(router.dispatch(make_request(http::verb::get, "/spaces/abc/nodes/def")));
    REQUIRE(res.result_int() == 200);
    CHECK(sid == "abc");
    CHECK(nid == "def");
}

TEST_CASE("404 for unknown paths") {
    auto router = make_router_with_ping();
    const auto res = ether::test::run(router.dispatch(make_request(http::verb::get, "/nope")));
    REQUIRE(res.result_int() == 404);
    CHECK(res[http::field::content_type] == "application/problem+json");
}

TEST_CASE("405 when the path exists but the method differs") {
    auto router = make_router_with_ping();
    const auto res = ether::test::run(router.dispatch(make_request(http::verb::post, "/ping")));
    REQUIRE(res.result_int() == 405);
    CHECK(res[http::field::content_type] == "application/problem+json");
}

TEST_CASE("query strings are stripped before matching") {
    auto router = make_router_with_ping();
    const auto res = ether::test::run(router.dispatch(make_request(http::verb::get, "/ping?x=1")));
    REQUIRE(res.result_int() == 200);
}

TEST_CASE("400 for unparseable targets") {
    auto router = make_router_with_ping();
    const auto res = ether::test::run(router.dispatch(make_request(http::verb::get, "bogus")));
    REQUIRE(res.result_int() == 400);
}

TEST_CASE("matched_route receives the serving pattern") {
    auto router = make_router_with_ping();
    std::string matched;
    (void)ether::test::run(router.dispatch(make_request(http::verb::get, "/ping"), &matched));
    CHECK(matched == "/ping");
}
