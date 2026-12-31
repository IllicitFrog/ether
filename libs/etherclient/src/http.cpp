#include "ether/client/http.hpp"

#include <boost/asio.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/asio/ssl/verify_context.hpp>
#include <boost/beast.hpp>
#include <boost/beast/ssl.hpp>
#include <cctype>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <optional>
#include <stdexcept>
#include <thread>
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

// Hard per-phase deadlines: the old beast expiry never fired through the
// ssl_stream, so a black-holed server froze the caller forever.
using phase_budget = std::chrono::seconds;
constexpr phase_budget kResolveBudget{5};
constexpr phase_budget kConnectBudget{5};
constexpr phase_budget kHandshakeBudget{15};
constexpr phase_budget kIoBudget{60};

// Completion state is heap-shared with the op's handler: a timed-out phase
// unwinds its frame, but a late (cancelled) delivery must never land in it.
struct phase_result {
    std::mutex m;
    boost::system::error_code ec;
    bool done = false;
};

template <typename Op, typename Cancel>
void run_bounded(net::io_context& io, Op&& op, phase_budget budget, std::string_view what,
                 Cancel&& cancel) {
    auto result = std::make_shared<phase_result>();
    std::forward<Op>(op)([result](const boost::system::error_code& err) {
        std::lock_guard lock{result->m};
        result->ec = err;
        result->done = true;
    });
    io.restart();
    io.run_for(budget);
    if (!result->done) {
        // Destroying an io_context with ops still registered is UB — cancel
        // and drain first so the throw unwinds a fully quiesced context.
        std::forward<Cancel>(cancel)();
        io.restart();
        io.run_for(phase_budget{1});
        throw std::runtime_error{std::string{what} + " timed out — the server did not answer"};
    }
    if (result->ec) {
        throw boost::system::system_error{result->ec};
    }
}

template <typename Stream, typename Cancel>
http_response talk(net::io_context& io, Stream& stream, const std::string& host,
                   const std::string& port, std::string_view method, std::string_view target,
                   std::span<const std::byte> body, std::string_view content_type,
                   const std::map<std::string, std::string>& headers, beast::flat_buffer& buf,
                   Cancel&& cancel, bool& response_bytes_seen, bool& keep_alive,
                   phase_budget io_budget = kIoBudget) {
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
    run_bounded(
        io,
        [&](auto&& handler) {
            http::async_write(stream, req, [&](const boost::system::error_code& ec, std::size_t) {
                handler(ec);
            });
        },
        kIoBudget, "sending the request", std::forward<Cancel>(cancel));

    http::response_parser<http::vector_body<std::byte>> parser;
    parser.body_limit(kMaxResponseBody);
    run_bounded(
        io,
        [&](auto&& handler) {
            http::async_read(stream, buf, parser,
                             [&](const boost::system::error_code& ec, std::size_t n) {
                                 // Response bytes before a failure mean the request ran:
                                 // a blind retry could then repeat a non-idempotent POST.
                                 if (ec && n > 0) {
                                     response_bytes_seen = true;
                                 }
                                 handler(ec);
                             });
        },
        io_budget, "reading the response", std::forward<Cancel>(cancel));
    http::response<http::vector_body<std::byte>> res = parser.release();

    keep_alive = res.keep_alive();
    response_bytes_seen = true;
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

// async_resolve's helper thread can outlive a timed-out frame (the windows
// post-login crash — the tray aborted on a system_error out of a lock_guard
// on a dead mutex): resolve on a self-owning thread with the state
// heap-shared with it, so an abandoned (detached) resolver destroys the
// last copy itself and never touches this frame.
tcp::resolver::results_type resolve_endpoints(const std::string& host, const std::string& port) {
    struct resolve_state {
        std::mutex m;
        std::condition_variable cv;
        bool done{false};
        boost::system::error_code ec;
        tcp::resolver::results_type endpoints;
    };
    auto state = std::make_shared<resolve_state>();
    std::thread resolver_thread{[host, port, state] {
        net::io_context thread_io;
        tcp::resolver resolver{thread_io};
        boost::system::error_code ec;
        auto results = resolver.resolve(host, port, ec);
        std::lock_guard lock{state->m};
        state->ec = ec;
        state->endpoints = std::move(results);
        state->done = true;
        state->cv.notify_one();
    }};
    bool ready = false;
    {
        std::unique_lock lock{state->m};
        ready = state->cv.wait_for(lock, kResolveBudget, [&] { return state->done; });
    }
    if (!ready) {
        resolver_thread.detach(); // its shared_ptr keeps the state alive; result is dropped
        throw std::runtime_error{"resolving the server timed out — the server did not answer"};
    }
    resolver_thread.join();
    if (state->ec) {
        throw boost::system::system_error{state->ec};
    }
    return std::move(state->endpoints);
}

} // namespace

// Connection state behind the header's PIMPL shell. Per-request resolve +
// connect + TLS handshake (+ the CA bundle load) turned an initial push into
// hours; one keep-alive connection instead, rebuilt only on close or failure.
struct http_transport::impl {
    void connect();
    void teardown();

    // Resolves once per endpoint-loss, with a cooldown after a failed
    // attempt: a timed-out resolve detaches its helper thread, so a hung
    // DNS must not leak one thread per try.
    void ensure_resolved() {
        if (!endpoints.empty()) {
            return;
        }
        if (std::chrono::steady_clock::now() < resolve_cooldown) {
            throw std::runtime_error{"name resolution is failing — will retry shortly"};
        }
        try {
            endpoints = resolve_endpoints(host, port);
        } catch (...) {
            resolve_cooldown = std::chrono::steady_clock::now() + std::chrono::seconds{30};
            throw;
        }
    }

    std::string host;
    std::string port;
    bool tls{false};
    bool verify{true};
    std::string pinned;
    std::string fingerprint;

    std::mutex m;
    // io is declared before the streams so reverse destruction order tears
    // the I/O objects down before the io_context they registered with.
    net::io_context io;
    tcp::resolver::results_type endpoints;
    std::chrono::steady_clock::time_point resolve_cooldown;
    std::optional<beast::tcp_stream> plain;
    std::optional<beast::ssl_stream<beast::tcp_stream>> secure;
    beast::flat_buffer buf;
    bool connected{false};
};

void http_transport::impl::connect() {
    if (!tls) {
        plain.emplace(io);
        const auto cancel = [&] { plain->cancel(); };
        run_bounded(
            io,
            [&](auto&& handler) {
                plain->async_connect(
                    endpoints,
                    [&](const boost::system::error_code& ec,
                        const tcp::resolver::results_type::endpoint_type&) { handler(ec); });
            },
            kConnectBudget, "connecting", cancel);
        connected = true;
        return;
    }
    // The TLS context is rebuilt per connection: set_default_verify_paths
    // loads the CA bundle from disk, and set_pinned_cert may have changed.
    ssl::context ctx{ssl::context::tls_client};
    ctx.set_options(ssl::context::default_workarounds | ssl::context::no_sslv2 |
                    ssl::context::no_sslv3 | ssl::context::no_tlsv1 | ssl::context::no_tlsv1_1);
    // Pinning replaces CA verification entirely: the handshake runs without
    // OpenSSL verification and the served certificate's fingerprint must
    // match the pin before any request bytes leave the process.
    const bool pinned_mode = !pinned.empty();
    if (verify && !pinned_mode) {
        ctx.set_verify_mode(ssl::verify_peer);
        ctx.set_default_verify_paths();
    } else {
        ctx.set_verify_mode(ssl::verify_none);
    }
    secure.emplace(io, ctx);
    // The OpenSSL macros carry C-style casts and 4.0 deprecates set1_host
    // (the portable hostname-check API across 3.x); silence both here.
    // GCC/clang take the diagnostic pragmas; MSVC has no equivalents for
    // these specific warnings and warns about the unknown pragmas instead.
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wold-style-cast"
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif
    SSL_set_tlsext_host_name(secure->native_handle(), host.c_str());
    if (verify && !pinned_mode) {
        // Hostname checking is NOT implied by verify_peer: without this,
        // any valid certificate for any name passes.
        SSL_set1_host(secure->native_handle(), host.c_str());
    }
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
    const auto cancel = [&] { secure->next_layer().cancel(); };
    run_bounded(
        io,
        [&](auto&& handler) {
            secure->next_layer().async_connect(
                endpoints, [&](const boost::system::error_code& ec,
                               const tcp::resolver::results_type::endpoint_type&) { handler(ec); });
        },
        kConnectBudget, "connecting", cancel);
    run_bounded(
        io,
        [&](auto&& handler) {
            secure->async_handshake(ssl::stream_base::client,
                                    [&](const boost::system::error_code& ec) { handler(ec); });
        },
        kHandshakeBudget, "securing the connection", cancel);
    // SSL_get1_peer_certificate hands over a new reference: digest it and
    // release it — without this, one certificate leaks per reconnect.
    X509* served = SSL_get1_peer_certificate(secure->native_handle());
    fingerprint = cert_fingerprint(served);
    X509_free(served);
    if (pinned_mode && fingerprint != pinned) {
        teardown();
        throw std::runtime_error{"certificate pin mismatch — the server certificate changed; "
                                 "delete the stored pin and sign in again"};
    }
    connected = true;
}

void http_transport::impl::teardown() {
    connected = false;
    endpoints = tcp::resolver::results_type{};
    buf.clear();
    boost::system::error_code ec;
    if (plain) {
        plain->socket().close(ec);
        plain.reset();
    }
    if (secure) {
        secure->next_layer().socket().close(ec);
        secure.reset();
    }
}

http_transport::http_transport(std::string host, std::string port, bool tls, bool verify)
    : impl_(std::make_unique<impl>()) {
    impl_->host = std::move(host);
    impl_->port = std::move(port);
    impl_->tls = tls;
    impl_->verify = verify;
}

http_transport::~http_transport() = default;

http_transport::http_transport(http_transport&&) noexcept = default;
http_transport& http_transport::operator=(http_transport&&) noexcept = default;

const std::string& http_transport::last_cert_fingerprint() const noexcept {
    std::lock_guard lock{impl_->m};
    return impl_->fingerprint;
}

const std::string& http_transport::pinned_cert() const noexcept {
    std::lock_guard lock{impl_->m};
    return impl_->pinned;
}

void http_transport::set_pinned_cert(std::string sha256_hex) {
    for (auto& c : sha256_hex) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    std::lock_guard lock{impl_->m};
    impl_->pinned = std::move(sha256_hex);
}

http_response http_transport::request(std::string_view method, std::string_view target,
                                      std::span<const std::byte> body,
                                      std::string_view content_type,
                                      const std::map<std::string, std::string>& headers) {
    return request_for(method, target, body, content_type, headers, kIoBudget);
}

http_response http_transport::request_for(std::string_view method, std::string_view target,
                                          std::span<const std::byte> body,
                                          std::string_view content_type,
                                          const std::map<std::string, std::string>& headers,
                                          std::chrono::seconds io_budget) {
    std::lock_guard lock{impl_->m};
    for (int attempt = 0;; ++attempt) {
        const bool reused = impl_->connected;
        bool response_seen = false;
        try {
            if (!impl_->connected) {
                impl_->ensure_resolved();
                impl_->connect();
            }
            http_response out;
            bool keep = false;
            if (impl_->tls) {
                const auto cancel = [&] { impl_->secure->next_layer().cancel(); };
                out =
                    talk(impl_->io, *impl_->secure, impl_->host, impl_->port, method, target, body,
                         content_type, headers, impl_->buf, cancel, response_seen, keep, io_budget);
            } else {
                const auto cancel = [&] { impl_->plain->cancel(); };
                out =
                    talk(impl_->io, *impl_->plain, impl_->host, impl_->port, method, target, body,
                         content_type, headers, impl_->buf, cancel, response_seen, keep, io_budget);
            }
            impl_->connected = keep;
            if (!impl_->connected) {
                impl_->teardown();
            }
            return out;
        } catch (const std::exception&) {
            impl_->teardown();
            // A reused connection the server closed while idle never ran the
            // request — reconnect and send once. Any other failure (timeout,
            // fresh connect, response bytes lost) surfaces: a retried POST
            // could run twice.
            if (!reused || response_seen || attempt == 1) {
                throw;
            }
        }
    }
}

http_response http_transport::request_stream(
    std::string_view method, std::string_view target, std::span<const std::byte> body,
    std::string_view content_type, const std::map<std::string, std::string>& headers,
    const std::function<void(const http_response&)>& on_headers,
    const std::function<bool(std::span<const std::byte>)>& sink, std::chrono::seconds io_budget) {
    std::lock_guard lock{impl_->m};
    for (int attempt = 0;; ++attempt) {
        const bool reused = impl_->connected;
        bool response_seen = false;
        try {
            if (!impl_->connected) {
                impl_->ensure_resolved();
                impl_->connect();
            }
            http::request<http::vector_body<std::byte>> req{
                http::string_to_verb(std::string{method}), std::string{target}, 11};
            req.set(http::field::host, impl_->host + ":" + impl_->port);
            req.set(http::field::user_agent, "ether-client/0.1");
            if (!content_type.empty()) {
                req.set(http::field::content_type, content_type);
            }
            for (const auto& [name, value] : headers) {
                req.set(name, value);
            }
            req.body().assign(body.begin(), body.end());
            req.prepare_payload();
            run_bounded(
                impl_->io,
                [&](auto&& handler) {
                    http::async_write(impl_->tls ? beast::get_lowest_layer(*impl_->secure)
                                                 : beast::get_lowest_layer(*impl_->plain),
                                      req, [&](const boost::system::error_code& ec, std::size_t) {
                                          handler(ec);
                                      });
                },
                kIoBudget, "sending the request", [&] { impl_->teardown(); });

            // The body buffer must be set before EVERY read — a zero-size
            // buffer reads as "body complete" and strands response bytes
            // on the connection.
            http::response_parser<http::buffer_body> parser;
            parser.body_limit(kMaxResponseBody);
            static constexpr std::size_t kStreamChunk = 256 * 1024;
            std::vector<char> chunk(kStreamChunk);
            auto read_slice = [&]() -> std::size_t {
                if (parser.is_done()) {
                    return 0;
                }
                parser.get().body().data = chunk.data();
                parser.get().body().size = chunk.size();
                run_bounded(
                    impl_->io,
                    [&](auto&& handler) {
                        http::async_read(impl_->tls ? beast::get_lowest_layer(*impl_->secure)
                                                    : beast::get_lowest_layer(*impl_->plain),
                                         impl_->buf, parser,
                                         [&](const boost::system::error_code& ec, std::size_t n) {
                                             // need_buffer is the parser's "buffer
                                             // full / header done" signal, not a failure.
                                             if (n > 0) {
                                                 response_seen = true;
                                             }
                                             handler(ec == http::error::need_buffer
                                                         ? boost::system::error_code{}
                                                         : ec);
                                         });
                    },
                    io_budget, "reading the response", [&] { impl_->teardown(); });
                return chunk.size() - parser.get().body().size;
            };
            const std::size_t first = read_slice();
            http_response head;
            head.status = static_cast<unsigned>(parser.get().result_int());
            if (auto type = parser.get().find(http::field::content_type);
                type != parser.get().end()) {
                head.content_type = std::string{type->value()};
            }
            on_headers(head);
            if (first > 0 &&
                !sink(std::span{reinterpret_cast<const std::byte*>(chunk.data()), first})) {
                throw std::runtime_error{"download cancelled"};
            }
            while (!parser.is_done()) {
                const std::size_t got = read_slice();
                if (got == 0) {
                    break;
                }
                if (!sink(std::span{reinterpret_cast<const std::byte*>(chunk.data()), got})) {
                    throw std::runtime_error{"download cancelled"};
                }
            }
            const bool keep = parser.keep_alive();
            impl_->connected = keep;
            if (!impl_->connected) {
                impl_->teardown();
            }
            return head;
        } catch (const std::exception&) {
            impl_->teardown();
            if (!reused || response_seen || attempt == 1) {
                throw;
            }
        }
    }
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
