// Connection-lifecycle behavior of http_transport, asserted against a probe
// server that counts accepted TCP connections: reuse must keep one accept,
// every close flavor must reconnect transparently without losing a request.
#include <atomic>
#include <boost/asio.hpp>
#include <boost/beast.hpp>
#include <catch2/catch_test_macros.hpp>
#include <ether/client/http.hpp>
#include <optional>
#include <string>
#include <thread>

namespace beast = boost::beast;
namespace http = beast::http;
namespace net = boost::asio;
using tcp = net::ip::tcp;

namespace {

// Probe server: answers every request with {"ok":true} on async accept (a
// blocking accept() is not woken by a cross-thread acceptor close — it hung
// the dtor's join). close_each answers Connection: close; drop_after_first
// kills the socket while it still looks alive, as an idle timeout would.
class probe_server {
  public:
    probe_server(bool close_each, bool drop_after_first)
        : close_each_{close_each}, drop_after_first_{drop_after_first} {
        boost::system::error_code ec;
        acceptor_.emplace(io_, tcp::endpoint{net::ip::make_address("127.0.0.1"), 0});
        acceptor_->listen(net::socket_base::max_listen_connections, ec);
        port_ = std::to_string(acceptor_->local_endpoint().port());
        do_accept();
        runner_ = std::thread{[this] { io_.run(); }};
    }

    ~probe_server() {
        boost::system::error_code ec;
        acceptor_->close(ec);
        io_.stop();
        runner_.join();
    }

    probe_server(const probe_server&) = delete;
    probe_server& operator=(const probe_server&) = delete;

    [[nodiscard]] const std::string& port() const noexcept { return port_; }
    [[nodiscard]] int accepted() const noexcept { return accepted_.load(); }

  private:
    void do_accept() {
        acceptor_->async_accept([this](const boost::system::error_code& ec, tcp::socket sock) {
            if (ec) {
                return; // acceptor closed: shut down
            }
            accepted_.fetch_add(1);
            serve(std::move(sock));
            do_accept();
        });
    }

    void serve(tcp::socket sock) {
        beast::flat_buffer buf;
        boost::system::error_code ec;
        for (;;) {
            http::request<http::string_body> req;
            http::read(sock, buf, req, ec);
            if (ec) {
                break;
            }
            const bool alive = !close_each_;
            http::response<http::string_body> res{http::status::ok, req.version()};
            res.body() = R"({"ok":true})";
            res.set(http::field::content_type, "application/json");
            res.prepare_payload();
            res.keep_alive(alive);
            http::write(sock, res, ec);
            if (ec) {
                break;
            }
            if (drop_after_first_ && !answered_) {
                // Kill the socket while the client believes the connection
                // is good — the stale-idle case.
                answered_ = true;
                break;
            }
            if (!alive) {
                break;
            }
        }
        boost::system::error_code ignore;
        sock.shutdown(tcp::socket::shutdown_both, ignore);
        sock.close(ignore);
    }

    bool close_each_;
    bool drop_after_first_;
    bool answered_{false};
    net::io_context io_;
    std::optional<tcp::acceptor> acceptor_;
    std::thread runner_;
    std::string port_;
    std::atomic<int> accepted_{0};
};

} // namespace

TEST_CASE("http transport keeps one connection alive across requests") {
    probe_server server{false, false};
    ether::client::http_transport client{"127.0.0.1", server.port(), false, false};
    for (int i = 0; i < 3; ++i) {
        const auto res = client.get("/ping");
        CHECK(res.status == 200);
    }
    CHECK(server.accepted() == 1);
}

TEST_CASE("http transport reconnects when the server drops an idle connection") {
    probe_server server{false, true};
    ether::client::http_transport client{"127.0.0.1", server.port(), false, false};
    CHECK(client.get("/ping").status == 200);
    // The server closed the socket after the first answer; this request rides
    // the dead connection into an empty read, reconnects and succeeds.
    const auto res = client.get("/ping");
    CHECK(res.status == 200);
    CHECK(server.accepted() == 2);
}

TEST_CASE("http transport reconnects when the server answers Connection: close") {
    probe_server server{true, false};
    ether::client::http_transport client{"127.0.0.1", server.port(), false, false};
    CHECK(client.get("/ping").status == 200);
    CHECK(client.get("/ping").status == 200);
    CHECK(server.accepted() == 2);
}
