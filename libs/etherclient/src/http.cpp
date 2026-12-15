#include "ether/client/http.hpp"

#include <boost/asio.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/asio/ssl/verify_context.hpp>
#include <boost/beast.hpp>
#include <boost/beast/ssl.hpp>
#include <condition_variable>
#include <iostream>
#include <memory>
#include <mutex>
#include <openssl/ssl.h>
#include <openssl/x509.h>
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
                   const std::map<std::string, std::string>& headers, Cancel&& cancel) {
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

    beast::flat_buffer buffer;
    http::response_parser<http::vector_body<std::byte>> parser;
    parser.body_limit(kMaxResponseBody);
    run_bounded(
        io,
        [&](auto&& handler) {
            http::async_read(
                stream, buffer, parser,
                [&](const boost::system::error_code& ec, std::size_t) { handler(ec); });
        },
        kIoBudget, "reading the response", std::forward<Cancel>(cancel));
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
    tcp::resolver::results_type endpoints;
    // async_resolve's helper thread can outlive a timed-out frame and write
    // through dead stack (the windows post-login crash) — resolve instead on
    // a self-owning thread, abandoned by flag rather than unwound under.
    {
        enum class resolve_state { waiting, done, abandoned };
        std::mutex m;
        std::condition_variable cv;
        resolve_state st = resolve_state::waiting;
        boost::system::error_code resolve_ec;
        std::thread resolver_thread{
            [host = host_, port = port_, &m, &cv, &st, &resolve_ec, &endpoints] {
                net::io_context thread_io;
                tcp::resolver resolver{thread_io};
                boost::system::error_code ec;
                auto results = resolver.resolve(host, port, ec);
                {
                    std::lock_guard lock{m};
                    if (st == resolve_state::waiting) {
                        resolve_ec = ec;
                        endpoints = std::move(results);
                        st = resolve_state::done;
                    } // else abandoned: the waiter is gone, drop the result
                }
                cv.notify_one();
            }};
        bool ready = false;
        {
            std::unique_lock lock{m};
            ready = cv.wait_for(lock, kResolveBudget, [&] { return st == resolve_state::done; });
        }
        if (!ready) {
            {
                std::lock_guard lock{m};
                st = resolve_state::abandoned;
            }
            resolver_thread.detach();
            throw std::runtime_error{"resolving the server timed out — the server did not answer"};
        }
        resolver_thread.join();
        if (resolve_ec) {
            throw boost::system::system_error{resolve_ec};
        }
    }

    if (!tls_) {
        beast::tcp_stream stream{io};
        const auto cancel = [&] { stream.cancel(); };
        run_bounded(
            io,
            [&](auto&& handler) {
                stream.async_connect(
                    endpoints,
                    [&](const boost::system::error_code& ec,
                        const tcp::resolver::results_type::endpoint_type&) { handler(ec); });
            },
            kConnectBudget, "connecting", cancel);
        http_response out =
            talk(io, stream, host_, port_, method, target, body, content_type, headers, cancel);
        boost::system::error_code ec;
        stream.socket().shutdown(tcp::socket::shutdown_both, ec);
        return out;
    }

    ssl::context ctx{ssl::context::tls_client};
    ctx.set_options(ssl::context::default_workarounds | ssl::context::no_sslv2 |
                    ssl::context::no_sslv3 | ssl::context::no_tlsv1 | ssl::context::no_tlsv1_1);
    // Pinning replaces CA verification entirely: the handshake runs without
    // OpenSSL verification and the served certificate's fingerprint must
    // match the pin before any request bytes leave the process.
    const bool pinned_mode = !pinned_.empty();
    if (verify_ && !pinned_mode) {
        ctx.set_verify_mode(ssl::verify_peer);
        ctx.set_default_verify_paths();
    } else {
        ctx.set_verify_mode(ssl::verify_none);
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
    const auto cancel = [&] { stream.next_layer().cancel(); };
    run_bounded(
        io,
        [&](auto&& handler) {
            stream.next_layer().async_connect(
                endpoints, [&](const boost::system::error_code& ec,
                               const tcp::resolver::results_type::endpoint_type&) { handler(ec); });
        },
        kConnectBudget, "connecting", cancel);
    run_bounded(
        io,
        [&](auto&& handler) {
            stream.async_handshake(ssl::stream_base::client,
                                   [&](const boost::system::error_code& ec) { handler(ec); });
        },
        kHandshakeBudget, "securing the connection", cancel);
    fingerprint_ = cert_fingerprint(SSL_get1_peer_certificate(stream.native_handle()));
    if (pinned_mode && fingerprint_ != pinned_) {
        throw std::runtime_error{"certificate pin mismatch — the server certificate changed; "
                                 "delete the stored pin and sign in again"};
    }
    http_response out =
        talk(io, stream, host_, port_, method, target, body, content_type, headers, cancel);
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
