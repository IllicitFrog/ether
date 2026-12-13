#pragma once

#include <cstdint>
#include <map>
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

// Synchronous HTTP/1.1 client over Boost.Beast, plain or TLS. One connection
// per request; blocking calls are meant to run on a worker thread. `verify`
// enables CA + hostname verification; `set_pinned_cert` switches to the SSH
// trust-on-first-use model instead — only the pinned certificate (SHA-256 of
// the DER leaf, lowercase hex) is accepted, which is what self-signed LAN
// deployments should store after the first connect.
class http_transport {
  public:
    http_transport(std::string host, std::string port, bool tls = false, bool verify = true);
    ~http_transport();

    http_transport(const http_transport&) = delete;
    http_transport& operator=(const http_transport&) = delete;

    // SHA-256 hex of the peer certificate served by the last TLS handshake,
    // populated even when verification is off. Empty until one happened.
    [[nodiscard]] const std::string& last_cert_fingerprint() const noexcept { return fingerprint_; }

    void set_pinned_cert(std::string sha256_hex);

    http_response request(std::string_view method, std::string_view target,
                          std::span<const std::byte> body, std::string_view content_type,
                          const std::map<std::string, std::string>& headers);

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
    std::string host_;
    std::string port_;
    bool tls_{false};
    bool verify_{true};
    std::string pinned_;
    std::string fingerprint_;
};

} // namespace ether::client
