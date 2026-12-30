#pragma once

#include <atomic>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <ether/http/federation.hpp>
#include <ether/http/metrics.hpp>
#include <ether/http/proxy.hpp>
#include <ether/http/router.hpp>
#include <ether/http/ws_hub.hpp>

namespace boost::asio::ssl {
class context;
}

namespace ether::http {

// WebSocket upgrade policy: requests to `path` are upgraded after authorize
// returns the watchable channels (nullopt rejects with 401) plus whether
// this socket is call-capable. on_close fires once per accepted socket at
// session end, so hosts can do liveness bookkeeping per capability.
struct ws_grant {
    std::vector<std::string> spaces;
    bool calls{false};
};

struct ws_config {
    std::string path;
    std::function<net::awaitable<std::optional<ws_grant>>(const request&)> authorize;
    std::function<net::awaitable<void>(const std::vector<std::string>& spaces, bool calls)>
        on_close;
};

// HTTP/1.1 listener serving a router, with keep-alive, an idle timeout, a
// request body cap, per-request JSON logging and metrics. TLS when a context
// is supplied; plain HTTP (dev mode) otherwise. Optionally serves WebSocket
// upgrades on one path, pushing hub messages per space.
class server {
  public:
    struct endpoint {
        std::string host;
        std::uint16_t port{0}; // 0 = bind an ephemeral port
    };

    // body_limit_overrides: target-suffix -> cap, for routes that carry
    // bundles too big for the default request cap (e.g. recipe imports).
    server(net::io_context& io, endpoint listen, router& routes, registry& metrics,
           std::optional<std::reference_wrapper<boost::asio::ssl::context>> tls = std::nullopt,
           ws_hub* hub = nullptr, const ws_config* ws = nullptr,
           std::size_t max_body_bytes = 1024 * 1024, const proxy::target* proxy = nullptr,
           std::vector<std::pair<std::string, std::size_t>> body_limit_overrides = {},
           federation_hooks* fed = nullptr);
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
    ws_hub* hub_;
    std::optional<ws_config> ws_;
    const proxy::target* proxy_ = nullptr;
    std::size_t max_body_bytes_;
    std::vector<std::pair<std::string, std::size_t>> body_limit_overrides_;
    federation_hooks* fed_ = nullptr;
    std::shared_ptr<std::atomic<std::size_t>> live_sessions_{
        std::make_shared<std::atomic<std::size_t>>(0)};
    std::shared_ptr<boost::asio::ip::tcp::acceptor> acceptor_;
    std::uint16_t port_{0};
    std::atomic<bool> stopped_{false};
};

} // namespace ether::http
