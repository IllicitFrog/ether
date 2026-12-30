#include <boost/asio/ssl.hpp>
#include <boost/beast.hpp>
#include <boost/json.hpp>
#include <catch2/catch_test_macros.hpp>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <ether/api/api.hpp>
#include <ether/auth/password.hpp>
#include <ether/auth/sessions.hpp>
#include <ether/client/api.hpp>
#include <ether/db/migrations.hpp>
#include <ether/http/metrics.hpp>
#include <ether/http/server.hpp>

#include "support.hpp"

namespace {

namespace beast = boost::beast;
namespace http = beast::http;
namespace net = boost::asio;
namespace ssl = net::ssl;
namespace json = boost::json;
namespace db = ether::db;
using tcp = net::ip::tcp;

// Self-signed; TLS with verification disabled, purely to exercise the TLS path.
constexpr std::string_view kCert = R"PEM(-----BEGIN CERTIFICATE-----
MIIC6jCCAdKgAwIBAgIUH171UIcFPJ0mel3pQjdH+/HKwT8wDQYJKoZIhvcNAQEL
BQAwFTETMBEGA1UEAwwKZXRoZXItdGVzdDAeFw0yNjEyMDcxNzIwMTdaFw0zNjEy
MDQxNzIwMTdaMBUxEzARBgNVBAMMCmV0aGVyLXRlc3QwggEiMA0GCSqGSIb3DQEB
AQUAA4IBDwAwggEKAoIBAQC5xeHDcCirYDj5acGAtrgZ+4j816ZKE/6WzcSFRK7d
o2r5xXGcVx3lmEGNTffqxwd3vU3EuCHk2TMFkn9C8apOEL9kT7l0lUNkLL8ZL56N
f47tV2QAvcXYzFfCnWevza5PScW6ozVNScRzmvLsJrV3z2Li5GfE4aJIluTgwcbI
lOKW4PAYiuvTdMi8gtiQEsrhf4l58Sm9IbAAL3KzJuYGbi1iTcRJn2DTJTnRO4pM
oU3C6ssxJUGy1BbHcrnF/jIitpkBFIVyUuj3MSOxtlOuSGnCAoSxjxXDf3/ywGmE
ZBqthx/phWYsF2NUQTvWngg8xDNby9e7utFrpo23P4BvAgMBAAGjMjAwMB0GA1Ud
DgQWBBR+SZFfYT/6WesqPYPdJBoCz2NT8zAPBgNVHRMBAf8EBTADAQH/MA0GCSqG
SIb3DQEBCwUAA4IBAQA1VDFvebunGrdCekwp8PU9YlTF0Gl95e1zSSCWF18kQUdK
mboX7ovEujxWbe9CLr4lkmCXPhEcQ5ILXqZqMpzz/OV/CdhVVq4AJXmmThVWeC+X
vWYdNvON7v1pB/C/NUzUGBaADkNCLUpf3/JRmA4ak+GD2xwaGqZbtzPmuzM78Y6m
hbgjmpUJObr4nKythP5OvfXzNBbGO/H7YYrEe7AQ+LTda2rhdM6tvf4rv756RMSu
MQsMCOPqIRwaEAG5AOzZ74SNl5XWOQ89hO1y+NUr2WQPAGFhGykiqktEnGsg9NCW
eO40PeyL6fXWHLtkj0wEJn7s6JDRAb3Q72drlnra
-----END CERTIFICATE-----
)PEM";

constexpr std::string_view kKey = R"PEM(-----BEGIN PRIVATE KEY-----
MIIEvAIBADANBgkqhkiG9w0BAQEFAASCBKYwggSiAgEAAoIBAQC5xeHDcCirYDj5
acGAtrgZ+4j816ZKE/6WzcSFRK7do2r5xXGcVx3lmEGNTffqxwd3vU3EuCHk2TMF
kn9C8apOEL9kT7l0lUNkLL8ZL56Nf47tV2QAvcXYzFfCnWevza5PScW6ozVNScRz
mvLsJrV3z2Li5GfE4aJIluTgwcbIlOKW4PAYiuvTdMi8gtiQEsrhf4l58Sm9IbAA
L3KzJuYGbi1iTcRJn2DTJTnRO4pMoU3C6ssxJUGy1BbHcrnF/jIitpkBFIVyUuj3
MSOxtlOuSGnCAoSxjxXDf3/ywGmEZBqthx/phWYsF2NUQTvWngg8xDNby9e7utFr
po23P4BvAgMBAAECggEAQGK+/nePAOaWmIr4z92ELS0qq0cqkR4g7K9gXzgQyyxq
VSsDV0YyTHLatVjChhJ5Ghz4KSgQRzqoHlRJ2y/a8LeJPgELq8ZX1w5TJS2F7FC7
frL9K+yZ96vK9t6LIzlMIprU9vy96o2YkuCvNP2tg1rTUQQMmwYAstvpc6R1eurX
02z9/xPyBVUlFa+Jotx0Fc07q8gZOQSu1KiYOaZ+vysJuGNcYdisoCBQm/ccYeEb
Z6W5ROFyhMxWPFJIrKH7gr7AD8gGshQ+e3g1TYX4SE1saQRja1OkU83i6jCGrYVF
UMkHE7n5gtXVvsa08StCglEJD3r5YD+2bskbNGnMwQKBgQDkLTesGcC7Im3Ofdc4
6pbJIJ1ElxgKwtcLoyt/7jVX72sFQnB0F2g2wZKoDfbro8geNfPVbmoKRnyrm7jw
ccKrWwYRkTWg5wjGAzgCizPKhJl7mG6poxl5yVBf1t2LmThzHsi84DvZatbSI92A
LzL93ZGts0aLxbOreTc+o8W3fwKBgQDQbPzx5knIiXRR66q1As3GiPHCxGAEv+79
yqO7kDBq+Xxfg7tyoB1CW+cXKIDp2IGTiOUBxK8vsFapwpxE0l2P4OM80dsrB3VR
rx/qBIxu/U2W7FL/9ab0rtle6GLM/VyghiyXmAGP2z/iZd/qXFTLx6K9MaNhKJNS
9MMBHJIvEQKBgGcmleNkZP90KgXOV8xwKKhV6SLH12ON/19QbWrRCiZtoojnJyUk
K8WNLrpwTa7rBJ27sDZNSvzILrX5mNqB4wpKBO1OIttRdmLls51axpgH58a6+1QO
2oZ23rHk1ZS1OJK6WO8hw4yfQuwOsKSxMbEYSDIpOHwZbQbYroPPz6MLAoGAf/ib
Ki96WA3FhNMNIkzRabgFsM+AIQpzxBIai/xRLi125vJsMkoLDQZ+kiKFXI9Zp+ti
qL5Jzh8YZu0do8gCOGgdPeegCQBwUTIUh0w5qaAPdr4tjAkZdJyyzGok17YsnEcl
tAJZ2ykERY7FeBEu41v1GPMUXIBcTJAJ93HCc/ECgYAtK5k3Af+TFvNxhUCqTbhA
xmzUW5zcKExZCvbYVzZ4HFQ4N+lfg7VrbKgZeCID/IxTzR4uiyo6RVBta7Sc8qM2
+ZnSTsivuM8PZykPfApqHLM7e4NeM/nQWJkKNoHKXWV6pRPkPBqV/5giz3Ec9+7U
VA6IsVjUQMuLBVIYO4dLXg==
-----END PRIVATE KEY-----
)PEM";

using body_request = http::request<http::string_body>;
using body_response = http::response<http::string_body>;

body_request make_request(http::verb method, std::string target, std::string body = std::string()) {
    body_request req{method, std::move(target), 11};
    if (!body.empty()) {
        req.set(http::field::content_type, "application/json");
        req.body() = std::move(body);
        req.prepare_payload();
    }
    return req;
}

body_request authorized(http::verb method, std::string target, const std::string& token,
                        std::string body = std::string()) {
    auto req = make_request(method, std::move(target), std::move(body));
    req.set(http::field::authorization, "Bearer " + token);
    return req;
}

// Sync clients run on the test thread while the server io_context runs on its
// own thread; one connection per request keeps the helpers trivial.
body_response tls_request(std::string_view host, std::string_view port, const body_request& req) {
    ssl::context ctx{ssl::context::tls_client};
    ctx.set_verify_mode(ssl::verify_none);

    net::io_context io;
    tcp::resolver resolver{io};
    tcp::socket socket{io};
    net::connect(socket, resolver.resolve(host, port));
    ssl::stream<tcp::socket> stream{std::move(socket), ctx};
    stream.handshake(ssl::stream_base::client);
    http::write(stream, req);
    beast::flat_buffer buffer;
    body_response res;
    http::read(stream, buffer, res);
    boost::system::error_code ec;
    stream.shutdown(ec);
    return res;
}

body_response plain_request(std::string_view host, std::string_view port, const body_request& req) {
    net::io_context io;
    tcp::resolver resolver{io};
    tcp::socket socket{io};
    net::connect(socket, resolver.resolve(host, port));
    http::write(socket, req);
    beast::flat_buffer buffer;
    body_response res;
    http::read(socket, buffer, res);
    return res;
}

json::object body_json(const body_response& res) {
    return json::parse(res.body()).as_object();
}

void expect_problem(const body_response& res, unsigned status) {
    REQUIRE(res.result_int() == status);
    CHECK(res[http::field::content_type] == "application/problem+json");
    const auto body = body_json(res);
    CHECK(body.at("status").as_int64() == static_cast<std::int64_t>(status));
    CHECK(body.contains("title"));
}

struct server_stack {
    ether::http::registry metrics;
    ether::http::router api;
    ether::http::router ops;
    ssl::context tls{ssl::context::tls_server};
    net::io_context io;
    std::unique_ptr<ether::http::server> api_server;
    std::unique_ptr<ether::http::server> ops_server;
    std::thread runner;

    explicit server_stack(db::pool& pool, etherd::auth_limits limits = {.login_per_min = 3,
                                                                        .register_per_min = 3}) {
        tls.use_certificate(net::const_buffer{kCert.data(), kCert.size()}, ssl::context::pem);
        tls.use_private_key(net::const_buffer{kKey.data(), kKey.size()}, ssl::context::pem);

        etherd::wire_api_routes(api, pool, {.time_cost = 1, .memory_kib = 8192, .parallelism = 1},
                                limits);
        etherd::wire_ops_routes(ops, pool, metrics);

        api_server = std::make_unique<ether::http::server>(
            io, ether::http::server::endpoint{"127.0.0.1", 0}, api, metrics, std::ref(tls));
        ops_server = std::make_unique<ether::http::server>(
            io, ether::http::server::endpoint{"127.0.0.1", 0}, ops, metrics);
        api_server->start();
        ops_server->start();
        runner = std::thread{[this] { io.run(); }};
    }

    ~server_stack() {
        if (api_server != nullptr) {
            api_server->stop();
        }
        if (ops_server != nullptr) {
            ops_server->stop();
        }
        io.stop();
        if (runner.joinable()) {
            runner.join();
        }
    }

    [[nodiscard]] std::string api_port() const { return std::to_string(api_server->port()); }
    [[nodiscard]] std::string ops_port() const { return std::to_string(ops_server->port()); }
};

} // namespace

TEST_CASE("auth end-to-end over TLS") {
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.migrate(db::embedded_migrations()));
    ether::test::run(pool.exec("TRUNCATE users, sessions, login_throttles CASCADE"));

    server_stack stack{pool};
    const std::string api_host = "127.0.0.1";
    const std::string ops_host = "127.0.0.1";

    SECTION("healthz on the plain ops listener") {
        const auto res =
            plain_request(ops_host, stack.ops_port(), make_request(http::verb::get, "/healthz"));
        REQUIRE(res.result_int() == 200);
        CHECK(res.body() == "ok");
    }

    SECTION("metrics on the plain ops listener") {
        plain_request(ops_host, stack.ops_port(), make_request(http::verb::get, "/healthz"));
        const auto res =
            plain_request(ops_host, stack.ops_port(), make_request(http::verb::get, "/metrics"));
        REQUIRE(res.result_int() == 200);
        CHECK(res.body().find("ether_http_requests_total") != std::string::npos);
        CHECK(res.body().find("ether_uptime_seconds") != std::string::npos);
    }

    SECTION("unauthenticated access is rejected") {
        expect_problem(
            tls_request(api_host, stack.api_port(), make_request(http::verb::get, "/api/v1/me")),
            401);
        expect_problem(tls_request(api_host, stack.api_port(),
                                   make_request(http::verb::get, "/api/v1/admin/ping")),
                       401);
    }

    SECTION("malformed registration is a 400 problem") {
        expect_problem(
            tls_request(api_host, stack.api_port(),
                        make_request(http::verb::post, "/api/v1/auth/register", "not json")),
            400);
        expect_problem(tls_request(api_host, stack.api_port(),
                                   make_request(http::verb::post, "/api/v1/auth/register",
                                                json::serialize(json::object{{"email", "x@y.z"}}))),
                       400);
        expect_problem(
            tls_request(api_host, stack.api_port(),
                        make_request(http::verb::post, "/api/v1/auth/register",
                                     json::serialize(json::object{{"username", "ab"},
                                                                  {"password", "long enough"}}))),
            400);
    }

    SECTION("register, login, me, logout over TLS") {
        const json::object credentials{{"username", "alice"},
                                       {"email", "alice@example.com"},
                                       {"password", "correct horse battery"}};
        const auto registered = tls_request(
            api_host, stack.api_port(),
            make_request(http::verb::post, "/api/v1/auth/register", json::serialize(credentials)));
        REQUIRE(registered.result_int() == 201);
        CHECK(body_json(registered).at("username").as_string() == "alice");
        CHECK(body_json(registered).at("email").as_string() == "alice@example.com");

        // The username is the identity: a second account cannot take it even
        // with a fresh email.
        const auto dup_username = tls_request(
            api_host, stack.api_port(),
            make_request(http::verb::post, "/api/v1/auth/register",
                         json::serialize(json::object{{"username", "alice"},
                                                      {"email", "other@example.com"},
                                                      {"password", "correct horse battery"}})));
        REQUIRE(dup_username.result_int() == 409);
        CHECK(body_json(dup_username).at("title").as_string() == "Username already taken");

        // The optional email is a contact field: still unique when present.
        const auto dup_email = tls_request(
            api_host, stack.api_port(),
            make_request(http::verb::post, "/api/v1/auth/register",
                         json::serialize(json::object{{"username", "pat"},
                                                      {"email", "alice@example.com"},
                                                      {"password", "correct horse battery"}})));
        REQUIRE(dup_email.result_int() == 409);
        CHECK(body_json(dup_email).at("title").as_string() == "Email already registered");

        // Email is optional: a bare username + password registers fine.
        const auto bare = tls_request(
            api_host, stack.api_port(),
            make_request(http::verb::post, "/api/v1/auth/register",
                         json::serialize(json::object{{"username", "noemail"},
                                                      {"password", "correct horse battery"}})));
        REQUIRE(bare.result_int() == 201);
        CHECK(body_json(bare).at("email").as_string().empty());

        const auto wrong_pw = tls_request(
            api_host, stack.api_port(),
            make_request(http::verb::post, "/api/v1/auth/login",
                         json::serialize(json::object{{"username", "alice"},
                                                      {"password", "totally wrong pass"}})));
        expect_problem(wrong_pw, 401);

        const auto unknown_user = tls_request(
            api_host, stack.api_port(),
            make_request(http::verb::post, "/api/v1/auth/login",
                         json::serialize(json::object{{"username", "nobody"},
                                                      {"password", "totally wrong pass"}})));
        expect_problem(unknown_user, 401);

        // The email is no longer a login name: only the username matches.
        expect_problem(tls_request(api_host, stack.api_port(),
                                   make_request(http::verb::post, "/api/v1/auth/login",
                                                json::serialize(json::object{
                                                    {"username", "alice@example.com"},
                                                    {"password", "correct horse battery"}}))),
                       401);

        const auto login = tls_request(
            api_host, stack.api_port(),
            make_request(http::verb::post, "/api/v1/auth/login",
                         json::serialize(json::object{{"username", "alice"},
                                                      {"password", "correct horse battery"}})));
        REQUIRE(login.result_int() == 200);
        const auto login_body = body_json(login);
        const auto token = std::string{login_body.at("token").as_string()};
        REQUIRE(token.size() == 64);
        CHECK(login_body.at("user").as_object().at("username").as_string() == "alice");

        const auto me = tls_request(api_host, stack.api_port(),
                                    authorized(http::verb::get, "/api/v1/me", token));
        REQUIRE(me.result_int() == 200);
        CHECK(body_json(me).at("username").as_string() == "alice");
        CHECK(body_json(me).at("email").as_string() == "alice@example.com");
        CHECK(body_json(me).at("role").as_string() == "user");

        expect_problem(tls_request(api_host, stack.api_port(),
                                   authorized(http::verb::get, "/api/v1/me", std::string(64, 'a'))),
                       401);

        expect_problem(tls_request(api_host, stack.api_port(),
                                   authorized(http::verb::get, "/api/v1/admin/ping", token)),
                       403);

        const auto logout = tls_request(api_host, stack.api_port(),
                                        authorized(http::verb::post, "/api/v1/auth/logout", token));
        REQUIRE(logout.result_int() == 204);

        expect_problem(tls_request(api_host, stack.api_port(),
                                   authorized(http::verb::get, "/api/v1/me", token)),
                       401);
    }

    SECTION("the typed client speaks TLS to the secure listener") {
        ether::client::api_client api{api_host, stack.api_port(), /*tls=*/true,
                                      /*verify=*/false};
        api.register_account("typed", "correct horse battery");
        api.login("typed", "correct horse battery");
        CHECK(api.token_valid());
        CHECK(api.username() == "typed");
        api.logout();
        CHECK_FALSE(api.token_valid());
    }

    SECTION("login brute force is throttled per username") {
        const json::object credentials{{"username", "brute"},
                                       {"password", "correct horse battery"}};
        REQUIRE(tls_request(api_host, stack.api_port(),
                            make_request(http::verb::post, "/api/v1/auth/register",
                                         json::serialize(credentials)))
                    .result_int() == 201);

        const auto attempt = [&](const std::string& password) {
            return tls_request(api_host, stack.api_port(),
                               make_request(http::verb::post, "/api/v1/auth/login",
                                            json::serialize(json::object{{"username", "brute"},
                                                                         {"password", password}})));
        };
        // Budget is 3/min: three failures consume it, the fourth is a 429
        // even with the correct password.
        expect_problem(attempt("wrong pass one"), 401);
        expect_problem(attempt("wrong pass two"), 401);
        expect_problem(attempt("wrong pass three"), 401);
        expect_problem(attempt("correct horse battery"), 429);

        // Buckets are per username: a different account is unaffected.
        const json::object other{{"username", "free"}, {"password", "other pass 12"}};
        REQUIRE(tls_request(
                    api_host, stack.api_port(),
                    make_request(http::verb::post, "/api/v1/auth/register", json::serialize(other)))
                    .result_int() == 201);
        REQUIRE(tls_request(
                    api_host, stack.api_port(),
                    make_request(http::verb::post, "/api/v1/auth/login", json::serialize(other)))
                    .result_int() == 200);
    }

    SECTION("five failed logins lock the account for a cooldown") {
        // Generous in-memory budget so the DB-backed lockout is what answers.
        server_stack generous{pool, {.login_per_min = 100, .register_per_min = 100}};
        const std::string port = generous.api_port();
        const json::object credentials{{"username", "lockme"},
                                       {"password", "correct horse battery"}};
        REQUIRE(tls_request(api_host, port,
                            make_request(http::verb::post, "/api/v1/auth/register",
                                         json::serialize(credentials)))
                    .result_int() == 201);
        const auto attempt = [&](const std::string& password) {
            return tls_request(api_host, port,
                               make_request(http::verb::post, "/api/v1/auth/login",
                                            json::serialize(json::object{{"username", "lockme"},
                                                                         {"password", password}})));
        };

        // Four failures are tolerated; a success clears the counter.
        expect_problem(attempt("wrong pass one"), 401);
        expect_problem(attempt("wrong pass two"), 401);
        REQUIRE(attempt("correct horse battery").result_int() == 200);
        // Five consecutive failures lock …
        expect_problem(attempt("wrong pass one"), 401);
        expect_problem(attempt("wrong pass two"), 401);
        expect_problem(attempt("wrong pass three"), 401);
        expect_problem(attempt("wrong pass four"), 401);
        expect_problem(attempt("wrong pass five"), 401);
        // … even for the correct password, during the cooldown.
        expect_problem(attempt("correct horse battery"), 429);

        // Locks are per username.
        const json::object other{{"username", "unlocked"}, {"password", "other pass 12"}};
        REQUIRE(tls_request(
                    api_host, port,
                    make_request(http::verb::post, "/api/v1/auth/register", json::serialize(other)))
                    .result_int() == 201);
        REQUIRE(tls_request(
                    api_host, port,
                    make_request(http::verb::post, "/api/v1/auth/login", json::serialize(other)))
                    .result_int() == 200);

        // After the cooldown the account logs in again (expiry simulated).
        ether::test::run(
            pool.exec("UPDATE login_throttles SET locked_until = now() - interval '1 second' "
                      "WHERE subject = 'lockme'"));
        REQUIRE(attempt("correct horse battery").result_int() == 200);

        // The lock lives in the DB: a fresh process still enforces it.
        expect_problem(attempt("wrong pass six"), 401);
        expect_problem(attempt("wrong pass seven"), 401);
        expect_problem(attempt("wrong pass eight"), 401);
        expect_problem(attempt("wrong pass nine"), 401);
        expect_problem(attempt("wrong pass ten"), 401);
        server_stack restarted{pool, {.login_per_min = 100, .register_per_min = 100}};
        expect_problem(tls_request(api_host, restarted.api_port(),
                                   make_request(http::verb::post, "/api/v1/auth/login",
                                                json::serialize(credentials))),
                       429);
    }

    SECTION("username case variants share one lockout counter") {
        server_stack generous{pool, {.login_per_min = 100, .register_per_min = 100}};
        const std::string port = generous.api_port();
        const json::object credentials{{"username", "CaseRot"},
                                       {"password", "correct horse battery"}};
        REQUIRE(tls_request(api_host, port,
                            make_request(http::verb::post, "/api/v1/auth/register",
                                         json::serialize(credentials)))
                    .result_int() == 201);
        const auto attempt = [&](const std::string& username, const std::string& password) {
            return tls_request(api_host, port,
                               make_request(http::verb::post, "/api/v1/auth/login",
                                            json::serialize(json::object{{"username", username},
                                                                         {"password", password}})));
        };
        // Usernames are citext: one account, one counter. Five failures
        // spread across spellings lock, though no single spelling failed
        // more than twice.
        expect_problem(attempt("CaseRot", "wrong pass one"), 401);
        expect_problem(attempt("caserot", "wrong pass two"), 401);
        expect_problem(attempt("CASEROT", "wrong pass three"), 401);
        expect_problem(attempt("CaSeRoT", "wrong pass four"), 401);
        expect_problem(attempt("caserot", "wrong pass five"), 401);
        expect_problem(attempt("CASEROT", "correct horse battery"), 429);
        // Exactly one durable row, keyed case-folded.
        const auto rows = ether::test::run(
            pool.query("SELECT subject::text FROM login_throttles WHERE subject ILIKE 'caserot'"));
        REQUIRE(rows.rows.size() == 1);
        CHECK(*rows.rows[0].cells.at(0) == "caserot");
    }

    SECTION("password change budgets wrong-current attempts") {
        const json::object credentials{{"username", "pwbudget"},
                                       {"password", "correct horse battery"}};
        REQUIRE(tls_request(api_host, stack.api_port(),
                            make_request(http::verb::post, "/api/v1/auth/register",
                                         json::serialize(credentials)))
                    .result_int() == 201);
        const auto login = tls_request(
            api_host, stack.api_port(),
            make_request(http::verb::post, "/api/v1/auth/login", json::serialize(credentials)));
        REQUIRE(login.result_int() == 200);
        const std::string token = std::string{body_json(login).at("token").as_string()};
        const auto change = [&](const std::string& current) {
            return tls_request(
                api_host, stack.api_port(),
                authorized(http::verb::post, "/api/v1/auth/password", token,
                           json::serialize(json::object{{"current", current},
                                                        {"next", "a better pass phrase"}})));
        };
        // Five wrong currents answer 401; the sixth is a 429 without an
        // argon2 run — a stolen token gets no unlimited guessing.
        for (int i = 1; i <= 5; ++i) {
            expect_problem(change("wrong pass " + std::to_string(i)), 401);
        }
        expect_problem(change("correct horse battery"), 429);
    }

    SECTION("the API listener serves no ops endpoints") {
        expect_problem(
            tls_request(api_host, stack.api_port(), make_request(http::verb::get, "/healthz")),
            404);
    }

    SECTION("default admin seeds once on an empty instance") {
        const auto seeded = ether::test::run(ether::auth::ensure_default_admin(
            pool, ether::auth::hash_password("admin123", ether::auth::password_params{})));
        REQUIRE(seeded.has_value());
        CHECK(seeded->username == "admin");
        CHECK(seeded->email == "admin@ether.local");
        CHECK(seeded->role == "admin");
        CHECK(seeded->must_change_password);

        const auto login =
            tls_request(api_host, stack.api_port(),
                        make_request(http::verb::post, "/api/v1/auth/login",
                                     json::serialize(json::object{{"username", "admin"},
                                                                  {"password", "admin123"}})));
        REQUIRE(login.result_int() == 200);
        const auto token = std::string{body_json(login).at("token").as_string()};
        expect_problem(tls_request(api_host, stack.api_port(),
                                   authorized(http::verb::get, "/api/v1/spaces", token)),
                       403);
        // The gate matches the path the way route matching does — decoded,
        // empty segments collapsed. Every spelling of the same route stays
        // locked until the password is rotated.
        for (const std::string& target :
             {std::string{"//api/v1/spaces"}, std::string{"/api//v1/spaces"},
              std::string{"/api/v1//spaces"}}) {
            expect_problem(
                tls_request(api_host, stack.api_port(), authorized(http::verb::get, target, token)),
                403);
        }

        // Non-empty table: the seeder must be a no-op.
        CHECK_FALSE(ether::test::run(ether::auth::ensure_default_admin(
                                         pool, ether::auth::hash_password(
                                                   "admin123", ether::auth::password_params{})))
                        .has_value());
    }
}

TEST_CASE("ws tickets are bounded and single-use") {
    etherd::ws_tickets tickets;
    std::vector<std::string> issued;
    issued.push_back(tickets.issue("first", false));
    // Flood past the cap: the live set stays bounded even though eviction
    // order among unordered entries is arbitrary.
    for (int i = 0; i < 5000; ++i) {
        issued.push_back(tickets.issue("u" + std::to_string(i), false));
    }
    int alive = 0;
    for (const auto& t : issued) {
        alive += tickets.consume(t).has_value() ? 1 : 0;
    }
    CHECK(alive <= 4096);
    CHECK(alive >= 1);
    // Consumed tickets do not come back.
    CHECK_FALSE(tickets.consume(issued.back()).has_value());
}
