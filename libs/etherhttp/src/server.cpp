#include "ether/http/server.hpp"
#include "ether/http/problem.hpp"

#include <boost/beast.hpp>
#include <boost/beast/ssl.hpp>
#include <chrono>
#include <memory>
#include <spdlog/spdlog.h>
#include <type_traits>

namespace ether::http {
namespace {

namespace beast = boost::beast;
namespace ssl = boost::asio::ssl;
using tcp = boost::asio::ip::tcp;

using plain_stream = beast::tcp_stream;
using tls_stream = beast::ssl_stream<plain_stream>;

constexpr auto kIdleTimeout = std::chrono::seconds{30};
constexpr std::size_t kMaxBodyBytes = 1024u * 1024u;

template <typename Stream> void set_idle_timeout(Stream& stream) {
    if constexpr (std::is_same_v<Stream, tls_stream>) {
        stream.next_layer().expires_after(kIdleTimeout);
    } else {
        stream.expires_after(kIdleTimeout);
    }
}

template <typename Stream>
net::awaitable<void> serve(Stream& stream, const router& routes, registry& metrics) {
    try {
        beast::flat_buffer buffer;
        for (;;) {
            set_idle_timeout(stream);
            http::request_parser<http::string_body> parser;
            parser.body_limit(kMaxBodyBytes);
            co_await http::async_read(stream, buffer, parser.get());
            const request req = parser.release();

            response res;
            std::string route_label{"unmatched"};
            const auto started = std::chrono::steady_clock::now();
            try {
                res = co_await routes.dispatch(req, &route_label);
            } catch (const http_error& err) {
                res = make_problem(err);
            } catch (const std::exception& err) {
                spdlog::warn("handler failed: {}", err.what());
                res = make_problem(http::status::internal_server_error, "Internal Server Error");
            }
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - started)
                                .count();
            metrics.inc("ether_http_requests_total",
                        {{"route", route_label}, {"code", std::to_string(res.result_int())}});
            spdlog::info("{} {} -> {} ({} ms)",
                         std::string_view{req.method_string().data(), req.method_string().size()},
                         std::string_view{req.target().data(), req.target().size()},
                         res.result_int(), ms);

            res.set(http::field::server, "etherd");
            res.keep_alive(req.keep_alive());
            res.prepare_payload();
            co_await http::async_write(stream, res);
            if (!res.keep_alive()) {
                break;
            }
        }
        if constexpr (std::is_same_v<Stream, tls_stream>) {
            boost::system::error_code ec;
            co_await stream.async_shutdown(net::redirect_error(net::use_awaitable, ec));
        } else {
            boost::system::error_code ec;
            stream.socket().shutdown(tcp::socket::shutdown_send, ec);
        }
    } catch (const std::exception&) {
        // Connection-level failures (EOF, reset, timeout, bad TLS) end the session.
    }
}

net::awaitable<void> tls_session(std::shared_ptr<tls_stream> stream, const router& routes,
                                 registry& metrics) {
    try {
        co_await stream->async_handshake(ssl::stream_base::server);
    } catch (const std::exception&) {
        co_return;
    }
    co_await serve(*stream, routes, metrics);
}

net::awaitable<void> plain_session(std::shared_ptr<plain_stream> stream, const router& routes,
                                   registry& metrics) {
    co_await serve(*stream, routes, metrics);
}

} // namespace

server::server(net::io_context& io, endpoint listen, router& routes, registry& metrics,
               std::optional<std::reference_wrapper<boost::asio::ssl::context>> tls)
    : io_(io), routes_(routes), metrics_(metrics), tls_(tls) {
    const auto address = net::ip::make_address(listen.host);
    const tcp::endpoint listen_ep{address, listen.port};
    acceptor_ = std::make_shared<tcp::acceptor>(io);
    acceptor_->open(listen_ep.protocol());
    acceptor_->set_option(net::socket_base::reuse_address(true));
    acceptor_->bind(listen_ep);
    acceptor_->listen(net::socket_base::max_listen_connections);
    port_ = acceptor_->local_endpoint().port();
}

server::~server() {
    stop();
}

void server::start() {
    net::co_spawn(io_, accept_loop(), net::detached);
}

void server::stop() {
    if (stopped_.exchange(true)) {
        return;
    }
    const auto acceptor = acceptor_;
    net::post(io_, [acceptor] {
        boost::system::error_code ec;
        acceptor->close(ec);
    });
}

net::awaitable<void> server::accept_loop() {
    for (;;) {
        tcp::socket socket{io_};
        try {
            co_await acceptor_->async_accept(socket);
        } catch (const boost::system::system_error& err) {
            if (err.code() == net::error::operation_aborted || !acceptor_->is_open()) {
                break;
            }
            continue;
        }
        if (tls_.has_value()) {
            auto stream = std::make_shared<tls_stream>(std::move(socket), tls_->get());
            net::co_spawn(io_,
                          tls_session(std::move(stream), std::cref(routes_), std::ref(metrics_)),
                          net::detached);
        } else {
            auto stream = std::make_shared<plain_stream>(std::move(socket));
            net::co_spawn(io_,
                          plain_session(std::move(stream), std::cref(routes_), std::ref(metrics_)),
                          net::detached);
        }
    }
}

} // namespace ether::http
