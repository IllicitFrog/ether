#include "ether/client/http.hpp"

#include <boost/asio.hpp>
#include <boost/beast.hpp>
#include <stdexcept>

namespace ether::client {

namespace {

namespace beast = boost::beast;
namespace http = beast::http;
namespace net = boost::asio;
using tcp = net::ip::tcp;

} // namespace

http_transport::http_transport(std::string host, std::string port)
    : host_(std::move(host)), port_(std::move(port)) {}

http_transport::~http_transport() = default;

http_response http_transport::request(std::string_view method, std::string_view target,
                                      std::span<const std::byte> body,
                                      std::string_view content_type,
                                      const std::map<std::string, std::string>& headers) {
    net::io_context io;
    tcp::resolver resolver{io};
    beast::tcp_stream stream{io};
    const auto endpoints = resolver.resolve(host_, port_);
    stream.connect(endpoints);
    stream.expires_after(std::chrono::seconds{60});

    http::request<http::vector_body<std::byte>> req{http::string_to_verb(std::string{method}),
                                                    std::string{target}, 11};
    req.set(http::field::host, host_ + ":" + port_);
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
    boost::system::error_code ec;
    stream.socket().shutdown(tcp::socket::shutdown_both, ec);

    http_response out;
    out.status = static_cast<unsigned>(res.result_int());
    if (auto type = res.find(http::field::content_type); type != res.end()) {
        out.content_type = std::string{type->value()};
    }
    out.body.assign(reinterpret_cast<const char*>(res.body().data()), res.body().size());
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
