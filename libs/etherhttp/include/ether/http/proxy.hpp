#pragma once

#include <boost/asio/awaitable.hpp>
#include <boost/beast.hpp>

#include <cstdint>
#include <string>

#include <ether/http/types.hpp>

namespace ether::http {

// Same-origin reverse proxy: requests under `prefix` (e.g. "/office/") are
// forwarded to a plain-HTTP upstream, so TLS-fronting a local service needs
// no external proxy — the browser only ever sees this server's origin.
namespace proxy {

struct target {
    std::string prefix; // must start and end with '/'
    std::string host;   // upstream to dial
    std::uint16_t port{0};
};

// Forwards one plain request (prefix stripped, hop-by-hop headers scrubbed,
// Host rewritten, X-Forwarded-* set so the upstream reports browser-facing
// URLs). `proto` is the scheme the CLIENT used ("http"/"https"). Returns 502
// as a problem response when the upstream is unreachable or speaks garbage.
net::awaitable<response> forward(const request& req, const target& t, std::string_view proto);

// Websocket upgrades become a raw bidirectional pipe after the handshake
// request is forwarded; bytes flow uninterpreted in both directions.
template <typename Stream>
net::awaitable<void> tunnel(Stream& client, const request& req, const target& t,
                            std::string_view proto);

} // namespace proxy
} // namespace ether::http
