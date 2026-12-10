#pragma once

#include <boost/asio.hpp>
#include <boost/beast/http.hpp>
#include <optional>
#include <vector>

namespace ether::http {

namespace net = boost::asio;
namespace http = boost::beast::http;

using field = http::field;
using status = http::status;
using verb = http::verb;

using request = http::request<http::string_body>;
using response_base = http::response<http::string_body>;

// Pull-based streaming body: yields chunks until nullopt. A response
// carrying one is written with chunked transfer-encoding, so large bodies
// never sit whole in memory.
struct body_source {
    virtual ~body_source() = default;
    virtual net::awaitable<std::optional<std::vector<std::byte>>> next() = 0;
};

// Plain string-body response with an optional streamed body attached.
// Implicitly constructible from ordinary responses, so handlers keep
// returning make_json(...) unchanged.
class response {
  public:
    response() = default;
    response(response_base plain) : plain_{std::move(plain)} {}
    response(status s, int version) : plain_{s, version} {}

    // Headers come from `head` (body is ignored); bytes from `src`.
    static response streamed(response_base head, std::unique_ptr<body_source> src) {
        response out;
        out.plain_ = std::move(head);
        out.stream_ = std::move(src);
        return out;
    }

    unsigned result_int() const { return plain_.result_int(); }
    status result() const { return plain_.result(); }
    template <typename Name, typename Value> void set(Name name, Value value) {
        plain_.set(name, value);
    }
    std::string& body() { return plain_.body(); }
    const std::string& body() const { return plain_.body(); }
    std::string_view operator[](field f) const { return plain_[f]; }
    void prepare_payload() {
        if (stream_ == nullptr) {
            plain_.prepare_payload();
        }
    }
    void keep_alive(bool value) { plain_.keep_alive(value); }
    bool keep_alive() const { return plain_.keep_alive(); }

    bool streamed() const { return stream_ != nullptr; }
    response_base& plain() { return plain_; }
    body_source& source() { return *stream_; }

  private:
    response_base plain_;
    std::unique_ptr<body_source> stream_;
};

} // namespace ether::http
