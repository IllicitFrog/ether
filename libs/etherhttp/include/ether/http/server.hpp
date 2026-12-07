#pragma once

#include <atomic>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>

#include <ether/http/metrics.hpp>
#include <ether/http/router.hpp>

namespace boost::asio::ssl {
class context;
}

namespace ether::http {

// HTTP/1.1 listener serving a router, with keep-alive, an idle timeout, a
// request body cap, per-request JSON logging and metrics. TLS when a context
// is supplied; plain HTTP (dev mode) otherwise.
class server {
  public:
    struct endpoint {
        std::string host;
        std::uint16_t port{0}; // 0 = bind an ephemeral port
    };

    server(net::io_context& io, endpoint listen, router& routes, registry& metrics,
           std::optional<std::reference_wrapper<boost::asio::ssl::context>> tls = std::nullopt);
    ~server();

    server(const server&) = delete;
    server& operator=(const server&) = delete;

    void start(); // spawn the accept loop on the io_context
    void stop();  // idempotent, safe from any thread
    [[nodiscard]] std::uint16_t port() const noexcept { return port_; }

  private:
    net::awaitable<void> accept_loop();

    net::io_context& io_;
    router& routes_;
    registry& metrics_;
    std::optional<std::reference_wrapper<boost::asio::ssl::context>> tls_;
    std::shared_ptr<boost::asio::ip::tcp::acceptor> acceptor_;
    std::uint16_t port_{0};
    std::atomic<bool> stopped_{false};
};

} // namespace ether::http
