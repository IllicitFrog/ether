#include "ether/http/server.hpp"
#include "ether/http/problem.hpp"

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/experimental/awaitable_operators.hpp>
#include <boost/beast.hpp>
#include <boost/beast/ssl.hpp>
#include <boost/url.hpp>
#include <chrono>
#include <memory>
#include <spdlog/spdlog.h>
#include <type_traits>

namespace ether::http {
namespace {

namespace beast = boost::beast;
namespace websocket = beast::websocket;
namespace ssl = boost::asio::ssl;
using tcp = boost::asio::ip::tcp;

using plain_stream = beast::tcp_stream;
using tls_stream = beast::ssl_stream<plain_stream>;

constexpr auto kIdleTimeout = std::chrono::seconds{30};
// A slow-but-real body transfer (chunk upload on a weak uplink) must not be
// cut by the idle deadline: headers get 30s, the body gets its own budget.
constexpr auto kBodyTimeout = std::chrono::seconds{300};
constexpr auto kHandshakeTimeout = std::chrono::seconds{10};
// Backstop against descriptor exhaustion; each session also holds a
// coroutine and buffer set.
constexpr std::size_t kMaxSessions = 1024;

struct session_ctx {
    const router& routes;
    registry& metrics;
    ws_hub* hub;
    const ws_config* ws;
    const proxy::target* proxy;
    std::size_t max_body_bytes;
    const std::vector<std::pair<std::string, std::size_t>>* body_limit_overrides;
    std::shared_ptr<std::atomic<std::size_t>> live;
    federation_hooks* fed;
};

class live_guard {
  public:
    explicit live_guard(const std::shared_ptr<std::atomic<std::size_t>>& count) : count_{count} {
        ++*count_;
    }
    ~live_guard() { --*count_; }
    live_guard(const live_guard&) = delete;
    live_guard& operator=(const live_guard&) = delete;

  private:
    std::shared_ptr<std::atomic<std::size_t>> count_;
};

template <typename Stream> void set_idle_timeout(Stream& stream) {
    if constexpr (std::is_same_v<Stream, tls_stream>) {
        stream.next_layer().expires_after(kIdleTimeout);
    } else {
        stream.expires_after(kIdleTimeout);
    }
}

template <typename Stream> void set_body_timeout(Stream& stream) {
    if constexpr (std::is_same_v<Stream, tls_stream>) {
        stream.next_layer().expires_after(kBodyTimeout);
    } else {
        stream.expires_after(kBodyTimeout);
    }
}

// Request targets land verbatim in the log; ?token= (media elements) and
// WOPI's access_token= would put live bearer credentials into journald.
std::string logged_target(const request& req) {
    static constexpr std::string_view kRedacted = "token=[redacted]";
    std::string out{req.target().data(), req.target().size()};
    for (auto pos = out.find("token="); pos != std::string::npos;
         pos = out.find("token=", pos + kRedacted.size())) {
        const auto end = out.find('&', pos);
        out.replace(pos, (end == std::string::npos ? out.size() : end) - pos, kRedacted);
    }
    return out;
}

template <typename Stream> void disable_idle_timeout(Stream& stream) {
    if constexpr (std::is_same_v<Stream, tls_stream>) {
        stream.next_layer().expires_never();
    } else {
        stream.expires_never();
    }
}

// WebSocket session: authorize, subscribe to the hub, then pump hub messages
// out while a reader watches for close frames. `||` ends the session when
// either side finishes and cancels the other.
template <typename Stream>
net::awaitable<void> run_ws(Stream& stream, const request& req, ws_hub& hub, const ws_config& ws) {
    using namespace net::experimental::awaitable_operators;

    disable_idle_timeout(stream);

    auto spaces = co_await ws.authorize(req);
    if (!spaces.has_value()) {
        response res = make_problem(http::status::unauthorized, "Missing or invalid token");
        co_await http::async_write(stream, res.plain());
        co_return;
    }

    websocket::stream<Stream&> ws_stream{stream};
    co_await ws_stream.async_accept(req);
    ws_stream.text(true);

    auto executor = co_await net::this_coro::executor;
    auto chan = hub.subscribe(executor, std::move(*spaces));

    auto reader = [&ws_stream, chan]() -> net::awaitable<void> {
        try {
            beast::flat_buffer buffer;
            for (;;) {
                co_await ws_stream.async_read(buffer);
                buffer.clear();
            }
        } catch (const std::exception&) {
            chan->cancel();
        }
    };
    auto writer = [&ws_stream, chan]() -> net::awaitable<void> {
        for (;;) {
            const std::string message = co_await chan->async_receive();
            co_await ws_stream.async_write(net::buffer(message));
        }
    };

    try {
        co_await (reader() || writer());
    } catch (const std::exception&) {
        // channel cancelled (peer closed) or write failure: session ends
    }
    hub.unsubscribe(chan);
}

template <typename Stream> net::awaitable<void> serve(Stream& stream, const session_ctx& ctx) {
    // The scheme the CLIENT used — proxied upstreams bake it into the URLs
    // they hand back (X-Forwarded-Proto).
    static constexpr std::string_view client_scheme =
        std::is_same_v<Stream, beast::tcp_stream> ? "http" : "https";
    try {
        beast::flat_buffer buffer;
        for (;;) {
            set_idle_timeout(stream);
            http::request_parser<http::string_body> parser;
            parser.body_limit(ctx.max_body_bytes);
            // Pass the parser itself: async_read(stream, buf, parser.get())
            // would resolve to the message overload, whose internal parser
            // enforces Beast's 1 MiB default request body limit.
            // Header first, then the body under its own longer deadline: one
            // absolute deadline over both would cut any transfer that needs
            // more than 30 seconds total.
            co_await http::async_read_header(stream, buffer, parser);
            // Per-path cap overrides: the header names the target, so a
            // bigger limit (recipe import bundles) applies only to the
            // configured suffixes, never the API at large.
            for (const auto& [suffix, cap] : *ctx.body_limit_overrides) {
                const std::string_view target = parser.get().target();
                if (target.size() >= suffix.size() && target.ends_with(suffix)) {
                    parser.body_limit(cap);
                    break;
                }
            }
            set_body_timeout(stream);
            co_await http::async_read(stream, buffer, parser);
            request req = parser.release();

            // Stamp the peer address so handlers can rate-limit per source
            // without socket access. Set by the server, never by the client.
            {
                boost::system::error_code ec;
                auto& wire = [&]() -> auto& {
                    if constexpr (std::is_same_v<Stream, plain_stream>) {
                        return stream.socket();
                    } else {
                        return stream.next_layer().socket();
                    }
                }();
                const auto remote = wire.remote_endpoint(ec);
                if (!ec) {
                    req.set("X-Ether-Remote-Addr", remote.address().to_string());
                }
            }

            // Federation endpoints authenticate by pinned-key signature, not
            // by session; unsigned or failed requests get a signed 401. The
            // gate matches on the normalized path — the raw target can spell
            // the same route as "//federation/v1/x" or "/federation%2Fv1%2Fx",
            // which the router would still serve.
            bool federated = false;
            const auto normalized = router::normalized_path(req);
            // The pairing bootstrap endpoints carry their own proof (inline
            // signature against the claimed key) and run their checks in the
            // route handler — same for the TOFU friend introduce and the
            // withdraw that cancels an ask before any pin exists.
            const bool bootstrap = normalized == "/federation/v1/pair/request" ||
                                   normalized == "/federation/v1/pair/status" ||
                                   normalized == "/federation/v1/pair/withdraw" ||
                                   normalized == "/federation/v1/social/introduce";
            if (ctx.fed != nullptr && normalized.starts_with("/federation/v1/") && !bootstrap) {
                const auto sender = ctx.fed->verify_request(req);
                if (!sender.has_value()) {
                    // The friend had a key once; tell the operator which one died.
                    spdlog::warn("federation request rejected (key {} ts {} nonce {})",
                                 std::string_view{req["X-Ether-Key"]},
                                 std::string_view{req["X-Ether-Timestamp"]},
                                 std::string_view{req["X-Ether-Nonce"]});
                    response reject{http::status::unauthorized, 11};
                    reject.set(http::field::content_type, "application/problem+json");
                    reject.body() = R"({"type":"about:blank","title":"Unauthorized",)"
                                    R"("status":401,"detail":"signature verification failed"})";
                    reject.prepare_payload();
                    ctx.fed->sign_response(reject.plain(), req["X-Ether-Nonce"]);
                    co_await http::async_write(stream, reject.plain());
                    continue;
                }
                // Hand the verified sender to the handlers: client-supplied
                // headers are never trusted for identity (set() overwrites).
                req.set("X-Ether-Verified-Domain", *sender);
                federated = true;
            }

            if (ctx.hub != nullptr && ctx.ws != nullptr && websocket::is_upgrade(req)) {
                const auto parsed = boost::urls::parse_origin_form(req.target());
                if (parsed.has_value() && parsed->path() == ctx.ws->path) {
                    co_await run_ws(stream, req, *ctx.hub, *ctx.ws);
                    co_return;
                }
            }

            response res;
            std::string route_label{"unmatched"};
            const auto started = std::chrono::steady_clock::now();

            // Same-origin reverse proxy (e.g. the office editor behind this
            // server's TLS): plain requests forward, upgrades tunnel raw.
            bool proxied = false;
            if (ctx.proxy != nullptr) {
                const auto parsed = boost::urls::parse_origin_form(req.target());
                // The prefix carries its trailing slash, so starts_with
                // cannot match a sibling like "/officefoo". encoded_path()
                // is the verbatim view; path() would allocate a decoded
                // temporary (Boost.URLs string-token API).
                if (parsed.has_value() && parsed->encoded_path().starts_with(ctx.proxy->prefix)) {
                    if (websocket::is_upgrade(req)) {
                        // The 30s idle deadline set before reading the request
                        // still arms every raw read below — an editor that sits
                        // still for half a minute would get its tunnel killed.
                        disable_idle_timeout(stream);
                        co_await proxy::tunnel(stream, req, *ctx.proxy, client_scheme);
                        co_return;
                    }
                    res = co_await proxy::forward(req, *ctx.proxy, client_scheme);
                    route_label = "proxy";
                    proxied = true;
                }
            }
            if (!proxied) {
                try {
                    res = co_await ctx.routes.dispatch(req, &route_label);
                } catch (const http_error& err) {
                    res = make_problem(err);
                } catch (const std::exception& err) {
                    spdlog::warn("handler failed: {}", err.what());
                    res =
                        make_problem(http::status::internal_server_error, "Internal Server Error");
                }
            }
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - started)
                                .count();
            ctx.metrics.inc("ether_http_requests_total",
                            {{"route", route_label}, {"code", std::to_string(res.result_int())}});
            spdlog::info("{} {} -> {} ({} ms)",
                         std::string_view{req.method_string().data(), req.method_string().size()},
                         logged_target(req), res.result_int(), ms);

            res.set(http::field::server, "etherd");
            res.set("x-content-type-options", "nosniff");
            res.set("referrer-policy", "no-referrer");
            // CSP headers enforce conjunctively: append frame-ancestors to
            // whatever policy the route set, never replace it.
            const std::string existing_csp{res[http::field::content_security_policy]};
            if (existing_csp.find("frame-ancestors") == std::string::npos) {
                if (existing_csp.empty()) {
                    res.set("content-security-policy", "frame-ancestors 'self'");
                } else {
                    res.set(http::field::content_security_policy,
                            existing_csp + "; frame-ancestors 'self'");
                }
            }
            if constexpr (std::is_same_v<Stream, tls_stream>) {
                // Only over TLS: browsers ignore HSTS on plain HTTP.
                res.set("strict-transport-security", "max-age=31536000");
            }
            res.keep_alive(req.keep_alive());
            res.prepare_payload();
            // Federation responses are signed — both the /federation/v1
            // channel and the cross-federation space proxy, whose requests
            // carry the same X-Ether-Nonce header on their way to /api/v1
            // routes (the nonce is peer-generated per request, so this is
            // not a signature oracle for forged responses).
            if (ctx.fed != nullptr && (!req["X-Ether-Nonce"].empty() || federated)) {
                ctx.fed->sign_response(res.plain(), req["X-Ether-Nonce"]);
            }
            // Fresh write budget: the deadline armed for reading must not
            // bound the response too, or long transfers get cut mid-stream.
            set_idle_timeout(stream);
            if (res.streamed()) {
                // Head first, then chunked frames pulled from the source:
                // a large download costs one chunk of memory, not its size.
                // beast's prepare_payload insists on a Content-Length for
                // string bodies; chunked framing is declared by hand.
                res.plain().set(http::field::transfer_encoding, "chunked");
                res.plain().erase(http::field::content_length);
                http::serializer<false, http::string_body, http::fields> head_sr{res.plain()};
                co_await http::async_write_header(stream, head_sr);
                while (auto part = co_await res.source().next()) {
                    if (part->empty()) {
                        continue;
                    }
                    std::string frame;
                    frame.reserve(part->size() + 16);
                    frame += std::format("{:x}\r\n", part->size());
                    frame.append(reinterpret_cast<const char*>(part->data()), part->size());
                    frame += "\r\n";
                    set_idle_timeout(stream); // stall limit per chunk, not total
                    co_await net::async_write(stream, net::buffer(frame), net::use_awaitable);
                }
                set_idle_timeout(stream);
                co_await net::async_write(stream, net::buffer("0\r\n\r\n", 5), net::use_awaitable);
            } else {
                co_await http::async_write(stream, res.plain());
            }
            if (!res.keep_alive()) {
                break;
            }
        }
        if constexpr (std::is_same_v<Stream, tls_stream>) {
            boost::system::error_code ec;
            co_await stream.async_shutdown(net::redirect_error(net::use_awaitable, ec));
        } else {
            boost::system::error_code ec;
            stream.socket().shutdown(tcp::socket::shutdown_send, ec);
        }
    } catch (const std::exception& err) {
        // Connection-level failures (EOF, reset, timeout, bad TLS) end the
        // session; they are routine for keep-alive sockets, so debug level.
        spdlog::debug("http session ended: {}", err.what());
    }
}

net::awaitable<void> tls_session(std::shared_ptr<tls_stream> stream, session_ctx ctx) {
    const live_guard guard{ctx.live};
    try {
        // A ClientHello followed by silence must not hold the socket (and a
        // coroutine) forever: serve() only arms deadlines once reading.
        stream->next_layer().expires_after(kHandshakeTimeout);
        co_await stream->async_handshake(ssl::stream_base::server);
    } catch (const std::exception&) {
        co_return;
    }
    co_await serve(*stream, ctx);
}

net::awaitable<void> plain_session(std::shared_ptr<plain_stream> stream, session_ctx ctx) {
    const live_guard guard{ctx.live};
    co_await serve(*stream, ctx);
}

} // namespace

server::server(net::io_context& io, endpoint listen, router& routes, registry& metrics,
               std::optional<std::reference_wrapper<boost::asio::ssl::context>> tls, ws_hub* hub,
               const ws_config* ws, std::size_t max_body_bytes, const proxy::target* proxy,
               std::vector<std::pair<std::string, std::size_t>> body_limit_overrides,
               federation_hooks* fed)
    : io_(io), routes_(routes), metrics_(metrics), tls_(tls), hub_(hub), proxy_(proxy),
      max_body_bytes_(max_body_bytes), body_limit_overrides_(std::move(body_limit_overrides)),
      fed_(fed) {
    if (ws != nullptr) {
        ws_ = *ws;
    }
    const auto address = net::ip::make_address(listen.host);
    const tcp::endpoint listen_ep{address, listen.port};
    acceptor_ = std::make_shared<tcp::acceptor>(io);
    acceptor_->open(listen_ep.protocol());
    acceptor_->set_option(net::socket_base::reuse_address(true));
    acceptor_->bind(listen_ep);
    acceptor_->listen(net::socket_base::max_listen_connections);
    port_ = acceptor_->local_endpoint().port();
}

server::~server() {
    stop();
}

void server::start() {
    net::co_spawn(io_, accept_loop(), net::detached);
}

void server::stop() {
    if (stopped_.exchange(true)) {
        return;
    }
    const auto acceptor = acceptor_;
    net::post(io_, [acceptor] {
        boost::system::error_code ec;
        acceptor->close(ec);
    });
}

net::awaitable<void> server::accept_loop() {
    for (;;) {
        tcp::socket socket{io_};
        try {
            co_await acceptor_->async_accept(socket);
        } catch (const boost::system::system_error& err) {
            if (err.code() == net::error::operation_aborted || !acceptor_->is_open()) {
                break;
            }
            continue;
        }
        const session_ctx ctx{std::cref(routes_),
                              std::ref(metrics_),
                              hub_,
                              ws_.has_value() ? &*ws_ : nullptr,
                              proxy_,
                              max_body_bytes_,
                              &body_limit_overrides_,
                              live_sessions_,
                              fed_};
        // Refuse (don't queue) beyond the cap: an attacker with 16k silent
        // sockets must not exhaust descriptors for real users.
        if (ctx.live->load(std::memory_order_relaxed) >= kMaxSessions) {
            boost::system::error_code ec;
            socket.shutdown(tcp::socket::shutdown_both, ec);
            socket.close(ec);
            continue;
        }
        if (tls_.has_value()) {
            auto stream = std::make_shared<tls_stream>(std::move(socket), tls_->get());
            net::co_spawn(io_, tls_session(std::move(stream), ctx), net::detached);
        } else {
            auto stream = std::make_shared<plain_stream>(std::move(socket));
            net::co_spawn(io_, plain_session(std::move(stream), ctx), net::detached);
        }
    }
}

} // namespace ether::http
