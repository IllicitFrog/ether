#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ether::client {

// Errors carry the RFC 9457 problem title/detail the server rendered.
class client_error : public std::runtime_error {
  public:
    client_error(unsigned status, std::string title, std::string detail = std::string())
        : std::runtime_error(detail.empty() ? title : detail), status_(status),
          title_(std::move(title)) {}

    [[nodiscard]] unsigned status() const noexcept { return status_; }
    [[nodiscard]] const std::string& title() const noexcept { return title_; }

  private:
    unsigned status_;
    std::string title_;
};

struct http_response {
    unsigned status{0};
    std::string content_type;
    std::string body;
};

// Streaming body consumer: return false to abort the transfer.
using body_sink = std::function<bool(std::span<const std::byte>)>;

// Synchronous HTTP/1.1 client over Boost.Beast, plain or TLS: one persistent
// keep-alive connection, reconnected transparently when the server closes an
// idle one; requests serialize on it. Blocking calls run on a worker thread.
// `verify` enables CA + hostname verification; `set_pinned_cert` switches to
// SSH-style trust-on-first-use — only the pinned certificate (SHA-256 of the
// DER leaf, lowercase hex) is accepted, which is what self-signed LAN
// deployments should store after the first connect.
class http_transport {
  public:
    http_transport(std::string host, std::string port, bool tls = false, bool verify = true);
    ~http_transport();

    // Movable only so sibling transports can live in containers; a
    // moved-from transport is an empty shell and must not be dialed.
    http_transport(http_transport&&) noexcept;
    http_transport& operator=(http_transport&&) noexcept;

    http_transport(const http_transport&) = delete;
    http_transport& operator=(const http_transport&) = delete;

    // SHA-256 hex of the peer certificate served by the last TLS handshake,
    // populated even when verification is off. Empty until one happened.
    [[nodiscard]] const std::string& last_cert_fingerprint() const noexcept;

    // The pin currently configured, if any (sibling transports copy it).
    [[nodiscard]] const std::string& pinned_cert() const noexcept;

    void set_pinned_cert(std::string sha256_hex);

    http_response request(std::string_view method, std::string_view target,
                          std::span<const std::byte> body, std::string_view content_type,
                          const std::map<std::string, std::string>& headers);
    // Same request with a custom read budget: long-running server work (a
    // pg_dump stream) needs minutes; the default is for content moves.
    http_response request_for(std::string_view method, std::string_view target,
                              std::span<const std::byte> body, std::string_view content_type,
                              const std::map<std::string, std::string>& headers,
                              std::chrono::seconds io_budget);

    // Streams the response body through sink (return false to abort) instead
    // of buffering it. on_headers fires before the first body byte — throw
    // from it to reject. Returns status and headers with an empty body.
    http_response request_stream(std::string_view method, std::string_view target,
                                 std::span<const std::byte> body, std::string_view content_type,
                                 const std::map<std::string, std::string>& headers,
                                 const std::function<void(const http_response&)>& on_headers,
                                 const std::function<bool(std::span<const std::byte>)>& sink,
                                 std::chrono::seconds io_budget = std::chrono::seconds{60});

    http_response get(std::string_view target,
                      const std::map<std::string, std::string>& headers = {});
    http_response post_json(std::string_view target, std::string_view json,
                            const std::map<std::string, std::string>& headers = {});
    http_response post_bytes(std::string_view target, std::span<const std::byte> bytes,
                             std::string_view content_type,
                             const std::map<std::string, std::string>& headers = {});
    http_response del(std::string_view target,
                      const std::map<std::string, std::string>& headers = {});

  private:
    struct impl;
    std::unique_ptr<impl> impl_;
};

} // namespace ether::client
