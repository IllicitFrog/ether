#include "ether/client/http.hpp"

#include <boost/asio.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/beast.hpp>
#include <boost/beast/ssl.hpp>
#include <stdexcept>
#include <utility>

namespace ether::client {

namespace {

namespace beast = boost::beast;
namespace http = beast::http;
namespace net = boost::asio;
namespace ssl = net::ssl;
using tcp = net::ip::tcp;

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
    http::response<http::vector_body<std::byte>> res;
    http::read(stream, buffer, res);

    http_response out;
    out.status = static_cast<unsigned>(res.result_int());
    if (auto type = res.find(http::field::content_type); type != res.end()) {
        out.content_type = std::string{type->value()};
    }
    out.body.assign(reinterpret_cast<const char*>(res.body().data()), res.body().size());
    return out;
}

} // namespace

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
    ctx.set_verify_mode(verify_ ? ssl::verify_peer : ssl::verify_none);
    if (verify_) {
        ctx.set_default_verify_paths();
    }
    beast::ssl_stream<beast::tcp_stream> stream{io, ctx};
    // SNI must match the name on the certificate for verification to pass.
    // The OpenSSL macro carries a C-style cast; silence the strict warning.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wold-style-cast"
    SSL_set_tlsext_host_name(stream.native_handle(), host_.c_str());
#pragma GCC diagnostic pop
    stream.next_layer().expires_after(std::chrono::seconds{5});
    stream.next_layer().connect(endpoints);
    stream.next_layer().expires_after(std::chrono::seconds{60});
    stream.handshake(ssl::stream_base::client);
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
