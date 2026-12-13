#include "ether/client/http.hpp"

#include <boost/asio.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/beast.hpp>
#include <boost/beast/ssl.hpp>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <stdexcept>
#include <utility>

namespace ether::client {

namespace {

namespace beast = boost::beast;
namespace http = beast::http;
namespace net = boost::asio;
namespace ssl = net::ssl;
using tcp = net::ip::tcp;

// The client serves downloads that legitimately exceed Beast's 8 MiB
// default response parser limit; content downloads are the whole point.
constexpr std::uint64_t kMaxResponseBody = 512ull * 1024 * 1024;

template <typename Stream>
http_response talk(Stream& stream, const std::string& host, const std::string& port,
                   std::string_view method, std::string_view target,
                   std::span<const std::byte> body, std::string_view content_type,
                   const std::map<std::string, std::string>& headers) {
    http::request<http::vector_body<std::byte>> req{http::string_to_verb(std::string{method}),
                                                    std::string{target}, 11};
    req.set(http::field::host, host + ":" + port);
    req.set(http::field::user_agent, "ether-client/0.1");
    if (!content_type.empty()) {
        req.set(http::field::content_type, content_type);
    }
    for (const auto& [name, value] : headers) {
        req.set(name, value);
    }
    req.body().assign(body.begin(), body.end());
    req.prepare_payload();
    http::write(stream, req);

    beast::flat_buffer buffer;
    http::response_parser<http::vector_body<std::byte>> parser;
    parser.body_limit(kMaxResponseBody);
    http::read(stream, buffer, parser);
    http::response<http::vector_body<std::byte>> res = parser.release();

    http_response out;
    out.status = static_cast<unsigned>(res.result_int());
    if (auto type = res.find(http::field::content_type); type != res.end()) {
        out.content_type = std::string{type->value()};
    }
    out.body.assign(reinterpret_cast<const char*>(res.body().data()), res.body().size());
    return out;
}

// SHA-256 of the DER leaf certificate, lowercase hex — the pin format.
std::string cert_fingerprint(X509* cert) {
    if (cert == nullptr) {
        return {};
    }
    unsigned char md[EVP_MAX_MD_SIZE];
    unsigned int len = 0;
    if (X509_digest(cert, EVP_sha256(), md, &len) != 1) {
        return {};
    }
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(len * 2);
    for (unsigned int i = 0; i < len; ++i) {
        out += kHex[md[i] >> 4];
        out += kHex[md[i] & 0x0f];
    }
    return out;
}

} // namespace

void http_transport::set_pinned_cert(std::string sha256_hex) {
    for (auto& c : sha256_hex) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    pinned_ = std::move(sha256_hex);
}

http_transport::http_transport(std::string host, std::string port, bool tls, bool verify)
    : host_{std::move(host)}, port_{std::move(port)}, tls_{tls}, verify_{verify} {}

http_transport::~http_transport() = default;

http_response http_transport::request(std::string_view method, std::string_view target,
                                      std::span<const std::byte> body,
                                      std::string_view content_type,
                                      const std::map<std::string, std::string>& headers) {
    net::io_context io;
    tcp::resolver resolver{io};
    const auto endpoints = resolver.resolve(host_, port_);

    if (!tls_) {
        beast::tcp_stream stream{io};
        // Connect under its own short clock: menu/dialog callers share this
        // transport, and a dead host must not hang them near a minute.
        stream.expires_after(std::chrono::seconds{5});
        stream.connect(endpoints);
        stream.expires_after(std::chrono::seconds{60});
        http_response out = talk(stream, host_, port_, method, target, body, content_type, headers);
        boost::system::error_code ec;
        stream.socket().shutdown(tcp::socket::shutdown_both, ec);
        return out;
    }

    ssl::context ctx{ssl::context::tls_client};
    ctx.set_options(ssl::context::default_workarounds | ssl::context::no_sslv2 |
                    ssl::context::no_sslv3 | ssl::context::no_tlsv1 | ssl::context::no_tlsv1_1);
    // Pinning replaces CA verification entirely: the pinned fingerprint is
    // the identity, exactly like a known_hosts entry.
    const bool pinned_mode = !pinned_.empty();
    ctx.set_verify_mode(verify_ || pinned_mode ? ssl::verify_peer : ssl::verify_none);
    if (verify_ && !pinned_mode) {
        ctx.set_default_verify_paths();
    }
    beast::ssl_stream<beast::tcp_stream> stream{io, ctx};
    // The OpenSSL macros carry C-style casts and 4.0 deprecates set1_host
    // (the portable hostname-check API across 3.x); silence both here.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wold-style-cast"
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
    SSL_set_tlsext_host_name(stream.native_handle(), host_.c_str());
    if (verify_ && !pinned_mode) {
        // Hostname checking is NOT implied by verify_peer: without this,
        // any valid certificate for any name passes.
        SSL_set1_host(stream.native_handle(), host_.c_str());
    }
#pragma GCC diagnostic pop
    if (pinned_mode) {
        // SSL_set_verify's callback carries no user data, so the pin rides
        // a thread-local armed only for this handshake (each request owns
        // its own io_context; transports are used from one thread).
        static thread_local std::string active_pin;
        struct pin_guard {
            ~pin_guard() { active_pin.clear(); }
        } guard;
        (void)guard;
        active_pin = pinned_;
        SSL_set_verify(
            stream.native_handle(), SSL_VERIFY_PEER,
            +[](int preverify, X509_STORE_CTX* store) -> int {
                if (active_pin.empty()) {
                    return preverify;
                }
                const auto* ssl = static_cast<const SSL*>(
                    X509_STORE_CTX_get_ex_data(store, SSL_get_ex_data_X509_STORE_CTX_idx()));
                X509* leaf = SSL_get_peer_certificate(const_cast<SSL*>(ssl));
                const std::string got = cert_fingerprint(leaf);
                X509_free(leaf);
                return got == active_pin ? 1 : 0;
            });
    }
    stream.next_layer().expires_after(std::chrono::seconds{5});
    stream.next_layer().connect(endpoints);
    stream.next_layer().expires_after(std::chrono::seconds{60});
    stream.handshake(ssl::stream_base::client);
    fingerprint_ = cert_fingerprint(SSL_get1_peer_certificate(stream.native_handle()));
    http_response out = talk(stream, host_, port_, method, target, body, content_type, headers);
    boost::system::error_code ec;
    stream.shutdown(ec); // server may close without a clean TLS shutdown
    return out;
}

http_response http_transport::get(std::string_view target,
                                  const std::map<std::string, std::string>& headers) {
    return request("GET", target, {}, "", headers);
}

http_response http_transport::post_json(std::string_view target, std::string_view json,
                                        const std::map<std::string, std::string>& headers) {
    const std::span<const std::byte> bytes{reinterpret_cast<const std::byte*>(json.data()),
                                           json.size()};
    return request("POST", target, bytes, "application/json", headers);
}

http_response http_transport::post_bytes(std::string_view target, std::span<const std::byte> bytes,
                                         std::string_view content_type,
                                         const std::map<std::string, std::string>& headers) {
    return request("POST", target, bytes, content_type, headers);
}

http_response http_transport::del(std::string_view target,
                                  const std::map<std::string, std::string>& headers) {
    return request("DELETE", target, {}, "", headers);
}

} // namespace ether::client
