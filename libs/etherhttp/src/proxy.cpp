#include "ether/http/proxy.hpp"

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/experimental/awaitable_operators.hpp>
#include <boost/asio/experimental/channel.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/beast/ssl.hpp>
#include <boost/url.hpp>

#include <array>
#include <chrono>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <utility>

#include <ether/http/problem.hpp>

namespace ether::http::proxy {
namespace {

namespace http = boost::beast::http;
using tcp_stream = boost::beast::tcp_stream;
using plain_stream = boost::beast::tcp_stream;
using tls_stream = boost::beast::ssl_stream<plain_stream>;
using done_channel = net::experimental::channel<void(boost::system::error_code)>;

// Hop-by-hop headers never travel through a proxy (RFC 9110 §7.6.1).
constexpr std::string_view kHopByHop[] = {"connection",          "keep-alive", "proxy-authenticate",
                                          "proxy-authorization", "te",         "trailer",
                                          "transfer-encoding",   "upgrade"};

bool is_hop_by_hop(std::string_view name) {
    for (const auto hop : kHopByHop) {
        if (boost::beast::iequals(name, hop)) {
            return true;
        }
    }
    return false;
}

// beast copies the target into the request's own storage on construction, so
// the local `out_target` only needs to outlive this call.
request build_upstream_request(const request& req, const target& t, bool is_upgrade,
                               std::string_view proto) {
    // Strip the prefix from the target, keep the query: /office/x?y -> /x?y.
    // encoded_path()/encoded_query() are views; path()/query() return owning
    // temporaries (Boost.URLs string-token API) and must not feed a view.
    std::string out_target{"/"};
    const auto parsed = boost::urls::parse_origin_form(req.target());
    if (parsed.has_value()) {
        auto path = parsed->encoded_path();
        if (path.size() >= t.prefix.size()) {
            path = path.substr(t.prefix.size() - 1); // keep the leading '/'
        }
        out_target.assign(path);
        if (!parsed->encoded_query().empty()) {
            out_target += "?";
            out_target.append(parsed->encoded_query());
        }
    }
    request out{req.method(), out_target, req.version()};
    out.body() = req.body();
    std::string_view client_host;
    for (const auto& field : req) {
        const auto name = field.name_string();
        if (boost::beast::iequals(name, "host")) {
            client_host = field.value();
        }
        // A websocket upgrade needs its Connection/Upgrade pair forwarded
        // verbatim; every other hop-by-hop header dies at this proxy.
        const bool hop =
            is_hop_by_hop(name) && !(is_upgrade && (boost::beast::iequals(name, "connection") ||
                                                    boost::beast::iequals(name, "upgrade")));
        if (!hop && !boost::beast::iequals(name, "host") &&
            !boost::beast::iequals(name, "content-length")) {
            // Insert by NAME, never field.name(): the enum for a header
            // outside beast's table is `unknown`, which serializes as the
            // literal "<unknown-field>" and breaks the upstream parser.
            out.insert(name, field.value());
        }
    }
    out.set(http::field::host, t.host + ":" + std::to_string(t.port));
    // Tell the upstream how the BROWSER reached us: services like the office
    // editor bake these into URLs handed back to the client (document cache
    // links, websockets), which must come back through this proxy.
    if (!client_host.empty()) {
        out.set(http::field::x_forwarded_host, client_host);
    }
    // Prefix carries its trailing slash; the header wants the path form.
    out.set("X-Forwarded-Prefix", std::string_view{t.prefix}.substr(0, t.prefix.size() - 1));
    out.set(http::field::x_forwarded_proto, proto);
    out.prepare_payload();
    return out;
}

net::awaitable<tcp_stream> dial(const target& t) {
    using namespace net::experimental::awaitable_operators;
    auto executor = co_await net::this_coro::executor;
    tcp_stream upstream{executor};
    net::ip::tcp::resolver resolver{executor};

    // async_resolve runs off the io loop — a synchronous resolve here froze
    // the whole server whenever the documentserver's name stalled. The
    // budget bounds a hung lookup so the client isn't held open-ended.
    net::steady_timer budget{executor};
    budget.expires_after(std::chrono::seconds{5});
    auto resolved =
        co_await (resolver.async_resolve(t.host, std::to_string(t.port), net::use_awaitable) ||
                  budget.async_wait(net::use_awaitable));
    if (resolved.index() == 1) {
        throw std::runtime_error{"resolving the documentserver timed out"};
    }
    upstream.expires_after(std::chrono::seconds{5});
    co_await upstream.async_connect(std::move(std::get<0>(resolved)), net::use_awaitable);
    co_return upstream;
}

// One tunnel direction: bytes flow uninterpreted until an error or EOF.
// The spawned wrappers below report completion through a channel so the
// tunnel only returns once BOTH directions have finished — a cancelled
// sibling must never outlive the streams it references.
template <typename Stream> void close_client(Stream& client) {
    boost::system::error_code ec;
    if constexpr (std::is_same_v<Stream, plain_stream>) {
        client.socket().close(ec);
    } else {
        client.next_layer().socket().close(ec);
    }
}

template <typename From, typename To> net::awaitable<void> pump(From& from, To& to) {
    std::array<char, 16384> bytes{};
    for (;;) {
        const std::size_t got =
            co_await from.async_read_some(net::buffer(bytes), net::use_awaitable);
        co_await net::async_write(to, net::buffer(bytes, got));
    }
}

} // namespace

net::awaitable<response> forward(const request& req, const target& t, std::string_view proto) {
    try {
        request out = build_upstream_request(req, t, false, proto);
        tcp_stream upstream = co_await dial(t);
        upstream.expires_after(std::chrono::seconds{30});
        co_await http::async_write(upstream, out);
        boost::beast::flat_buffer buffer;
        http::response_parser<http::string_body> parser;
        // Bundled editor assets are a few MB; cap generously, not tightly.
        parser.body_limit(64ull * 1024 * 1024);
        co_await http::async_read(upstream, buffer, parser);
        http::response<http::string_body> res = parser.release();
        for (const auto hop : kHopByHop) {
            res.erase(http::string_to_field(hop));
        }
        co_return res;
    } catch (const std::exception& err) {
        co_return make_problem(http::status::bad_gateway, "Upstream unreachable", err.what());
    }
}

template <typename Stream>
net::awaitable<void> tunnel(Stream& client, const request& req, const target& t,
                            std::string_view proto) {
    auto executor = co_await net::this_coro::executor;
    tcp_stream upstream = co_await dial(t);
    upstream.expires_never();
    request handshake = build_upstream_request(req, t, true, proto);
    co_await http::async_write(upstream, handshake);

    auto upstream_ptr = std::make_shared<tcp_stream>(std::move(upstream));
    auto done = std::make_shared<done_channel>(executor, 2);
    net::co_spawn(executor, pump(*upstream_ptr, client),
                  [done](std::exception_ptr) { done->try_send(boost::system::error_code{}); });
    net::co_spawn(executor, pump(client, *upstream_ptr),
                  [done](std::exception_ptr) { done->try_send(boost::system::error_code{}); });

    // First direction to end (EOF/error) tears both sockets down so the
    // sibling errors out promptly; the second receive joins it before this
    // frame returns — a pump must never outlive the streams it references.
    (void)co_await done->async_receive(net::use_awaitable);
    // Close is enough: the sibling's pending read errors out immediately;
    // no graceful shutdown needed for a tunnel being torn down.
    try {
        upstream_ptr->close();
    } catch (...) {
    }
    close_client(client);
    (void)co_await done->async_receive(net::use_awaitable);
    co_return;
}

template net::awaitable<void> tunnel<plain_stream>(plain_stream&, const request&, const target&,
                                                   std::string_view);
template net::awaitable<void> tunnel<tls_stream>(tls_stream&, const request&, const target&,
                                                 std::string_view);

} // namespace ether::http::proxy
