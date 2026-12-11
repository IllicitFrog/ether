#include <boost/asio.hpp>
#include <boost/beast.hpp>
#include <boost/beast/websocket.hpp>
#include <catch2/catch_test_macros.hpp>
#include <string>
#include <thread>

#include <ether/http/metrics.hpp>
#include <ether/http/proxy.hpp>
#include <ether/http/server.hpp>

#include "support.hpp"

namespace {

namespace beast = boost::beast;
namespace http = beast::http;
namespace net = boost::asio;
namespace websocket = beast::websocket;
using ether::test::body_request;
using ether::test::body_response;

// Plain-HTTP stub upstream: echoes the request path back in the body, and
// upgrades /ws into a websocket echo server.
net::awaitable<void> stub_upstream(net::ip::tcp::socket sock) {
    try {
        beast::flat_buffer buffer;
        for (;;) {
            http::request<http::string_body> req;
            co_await http::async_read(sock, buffer, req);
            if (websocket::is_upgrade(req)) {
                websocket::stream<net::ip::tcp::socket> ws{std::move(sock)};
                co_await ws.async_accept(req);
                for (;;) {
                    beast::flat_buffer frame;
                    co_await ws.async_read(frame);
                    co_await ws.async_write(frame.data());
                }
            }
            http::response<http::string_body> res{http::status::ok, 11};
            res.set(http::field::content_type, "text/plain");
            res.body() = std::string{req.target()} + " body=" + req.body() +
                         " hint=" + std::string{req["Sec-CH-UA"]} +
                         " fwd=" + std::string{req[http::field::x_forwarded_host]} + "," +
                         std::string{req[http::field::x_forwarded_proto]} + "," +
                         std::string{req["X-Forwarded-Prefix"]};
            res.prepare_payload();
            co_await http::async_write(sock, res);
        }
    } catch (const std::exception&) {
        // connection over
    }
}

body_response fetch(const std::string& port, const body_request& req) {
    net::io_context io;
    beast::tcp_stream stream{io};
    stream.connect(net::ip::tcp::resolver{io}.resolve("127.0.0.1", port));
    http::write(stream, req);
    beast::flat_buffer buffer;
    body_response res;
    http::read(stream, buffer, res);
    boost::system::error_code ec;
    stream.socket().shutdown(net::ip::tcp::socket::shutdown_both, ec);
    return res;
}

} // namespace

TEST_CASE("reverse proxy strips the prefix and forwards", "[proxy]") {
    net::io_context stub_io;
    net::ip::tcp::acceptor stub{stub_io, {net::ip::tcp::v4(), 0}};
    const auto stub_port = std::to_string(stub.local_endpoint().port());
    net::co_spawn(
        stub_io,
        [&]() -> net::awaitable<void> {
            for (;;) {
                auto sock = co_await stub.async_accept(net::use_awaitable);
                net::co_spawn(stub_io, stub_upstream(std::move(sock)), net::detached);
            }
        },
        net::detached);
    // Work guard keeps run() alive between connections.
    auto stub_guard = net::make_work_guard(stub_io);
    std::thread stub_runner{[&] { stub_io.run(); }};

    ether::http::router routes;
    ether::http::registry metrics;
    ether::http::proxy::target target{.prefix = "/office/",
                                      .host = "127.0.0.1",
                                      .port = static_cast<std::uint16_t>(std::stoi(stub_port))};
    ether::http::server server{stub_io, {"127.0.0.1", 0}, routes,      metrics, std::nullopt,
                               nullptr, nullptr,          1024 * 1024, &target};
    server.start();
    const std::string port = std::to_string(server.port());

    SECTION("GET: prefix stripped, response relayed") {
        body_request req{http::verb::get, "/office/some/path?query=1", 11};
        req.set(http::field::host, "localhost:9999");
        const auto res = fetch(port, req);
        REQUIRE(res.result_int() == 200);
        // X-Forwarded-* must name the browser's origin, so upstreams build
        // URLs that come back through this proxy instead of their own.
        CHECK(res.body() == "/some/path?query=1 body= hint= fwd=localhost:9999,http,/office");
    }

    SECTION("headers unknown to beast survive by name (sec-ch-ua)") {
        body_request req{http::verb::get, "/office/some/path", 11};
        req.set("Sec-CH-UA", "\"Chromium\";v=\"131\"");
        const auto res = fetch(port, req);
        REQUIRE(res.result_int() == 200);
        // Inserting by enum id would serialize as "<unknown-field>".
        CHECK(res.body() == "/some/path body= hint=\"Chromium\";v=\"131\" fwd=,http,/office");
    }

    SECTION("POST: body and headers travel") {
        body_request req{http::verb::post, "/office/echo", 11};
        req.set(http::field::content_type, "text/plain");
        req.body() = "hello proxy";
        req.prepare_payload();
        const auto res = fetch(port, req);
        REQUIRE(res.result_int() == 200);
        CHECK(res.body() == "/echo body=hello proxy hint= fwd=,http,/office");
    }

    SECTION("paths outside the prefix are not proxied") {
        const auto res = fetch(port, body_request{http::verb::get, "/other", 11});
        CHECK(res.result_int() == 404); // empty router: not a proxy pass-through
    }

    SECTION("websocket upgrade tunnels both directions") {
        net::io_context io;
        websocket::stream<beast::tcp_stream> ws{io};
        beast::get_lowest_layer(ws).connect(net::ip::tcp::resolver{io}.resolve("127.0.0.1", port));
        ws.handshake("127.0.0.1", "/office/ws");
        ws.write(net::buffer(std::string{"tunnel ping"}));
        beast::flat_buffer frame;
        ws.read(frame);
        CHECK(beast::buffers_to_string(frame.data()) == "tunnel ping");
        ws.close(websocket::close_code::normal);
    }

    server.stop();
    stub_guard.reset();
    stub_io.stop();
    stub_runner.join();
}
