#pragma once

// Federation v1 — chat relay across closed friend pairs ([[friends]]).
//
// Trust model: each server holds an ed25519 instance keypair in the storage
// root; friend configs pin the remote PUBLIC key by file path. Friend links
// ride opportunistic TLS (self-signed accepted) because every request AND
// response is signed and the pinned key is the identity — the SSH model.
// Requests sign method·target·body-hash·timestamp·nonce·recipient·sender
// (±30s window, nonce cache): binding the recipient stops a friend from
// replaying a captured request at a third server. Responses sign
// status·body-hash·request-nonce, which closes the response-tampering hole a
// request-only scheme leaves open.

#include <boost/asio/awaitable.hpp>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <ether/core/config.hpp>
#include <ether/db/pool.hpp>
#include <ether/http/federation.hpp>
#include <ether/http/json.hpp>
#include <ether/http/router.hpp>
#include <ether/http/types.hpp>

namespace ether::fed {

namespace net = boost::asio;

// A pinned friend, loaded from [[friends]] + the keys file at boot.
struct friend_pin {
    std::string domain;
    std::string pair;           // "client" (dials out) | "server" (listens)
    std::string public_key_b64; // raw ed25519 public key, base64
    std::string fingerprint;    // short sha256 hex of the raw key
};

// This server's federation identity. Construct once at boot; shared into the
// http server (request verification + response signing) and the client loop.
class instance final : public http::federation_hooks {
  public:
    // Loads (or generates) the instance keypair under the storage root and
    // pins every friend's public key from its configured path. Throws on a
    // missing or unparsable key file — fail-fast beats a silently open pair.
    instance(const std::string& storage_root, std::string domain,
             const std::vector<core::friend_server>& friends);

    const std::string& domain() const { return domain_; }
    const std::string& fingerprint() const { return fingerprint_; }
    const std::vector<friend_pin>& friends() const { return friends_; }
    const friend_pin* friend_by_domain(std::string_view domain) const;

    // Request headers (Key/Timestamp/Nonce/Signature) for an outgoing call.
    struct signed_headers {
        std::string key;
        std::string timestamp;
        std::string nonce;
        std::string signature;
    };
    signed_headers sign_request(std::string_view method, std::string_view target,
                                std::string_view body, std::string_view recipient_domain) const;
    signed_headers sign_response(unsigned status, std::string_view body,
                                 std::string_view request_nonce) const;

    // Returns the pinned friend on success; nullopt on any verification
    // failure (bad headers, stale timestamp, unknown key, bad signature,
    // replayed nonce, wrong recipient). `now` is injectable for tests.
    std::optional<friend_pin> verify_request(const http::request& req, std::int64_t now);
    bool verify_response(const http::response_base& res, const friend_pin& friend_,
                         std::string_view request_nonce) const;

    // federation_hooks — the http server calls these on /federation/v1/*.
    std::optional<std::string> verify_request(const http::request& req) override;
    void sign_response(http::response_base& res, std::string_view request_nonce) override;

  private:
    std::string domain_;
    std::string fingerprint_;
    std::string private_key_pem_;
    std::vector<friend_pin> friends_;
    // Replay cache: nonces seen per domain within the timestamp window.
    std::vector<std::pair<std::string, std::string>> seen_;
    std::size_t seen_cursor_ = 0;
};

// ---- endpoints (wired under /federation/v1, all signed) ----------------------
//
// GET  /federation/v1/ping                      handshake + identity probe
// GET  /federation/v1/directory/{username}      chat public key of a local user
// GET  /federation/v1/updates?after=<seq>       my outbox for the friend
// POST /federation/v1/ingest                    friend pushes its outbox events
void wire_federation_routes(http::router& routes, db::pool& pool, instance& fed);

// ---- replication plumbing (DB side, no crypto) -------------------------------

// Appends one event destined for a friend's mirror.
net::awaitable<void> outbox_append(db::pool& pool, std::string_view domain, std::string_view kind,
                                   const http::json::value& payload);

// Applies a batch of the friend's outbox events locally (mirror or home
// side — the applier is symmetric). Resolves principals by (username,
// domain): a principal whose domain equals mine or is empty is a local
// user; anything else is a shadow row created on demand. `emitter_domain`
// is the friend that sent the events — mirror rows carry it as origin.
net::awaitable<void> apply_events(db::pool& pool, std::string_view my_domain,
                                  std::string_view emitter_domain, const http::json::value& events);

// ---- client role -------------------------------------------------------------

// The pair=client loop: push my pending outbox, pull the friend's, apply,
// advance cursors. Backs off on failure; never throws out of the loop. The
// caller owns `clock` — cancelling it stops the loop cleanly on shutdown.
net::awaitable<void> client_loop(net::io_context& io, instance& fed, db::pool& pool,
                                 std::shared_ptr<net::steady_timer> clock);

// Admin view: GET /api/v1/admin/friends (auth'd, admin only).
void wire_friend_status(http::router& routes, db::pool& pool, const instance& fed);

// One signed call to a friend. Opportunistic TLS: certificate errors ignored,
// the signature is the identity. Throws http_error on unreachable/failed.
net::awaitable<http::json::value> call(const net::any_io_executor& ex, const instance& fed,
                                       const friend_pin& friend_, std::string_view method,
                                       std::string_view target, const http::json::value& body = {});

} // namespace ether::fed
