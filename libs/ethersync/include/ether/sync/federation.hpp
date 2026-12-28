#pragma once

// Federation v1 — signed peer channel across admin-paired or TOFU-pinned
// servers.
//
// Trust model: each server holds an ed25519 instance keypair in the storage
// root; the remote PUBLIC key is pinned in the federation_peers table — by
// an admin approving a pairing request, or TOFU on a first signed friend
// request. Peer links ride opportunistic TLS (self-signed accepted) because
// every request AND response is signed and the pinned key is the identity —
// the SSH model. Requests sign method·target·body-hash·timestamp·nonce·
// recipient·sender (±30s window, nonce cache): binding the recipient stops
// a peer from replaying a captured request at a third server. Responses sign
// status·body-hash·request-nonce, which closes the response-tampering hole
// a request-only scheme leaves open.

#include <boost/asio/awaitable.hpp>
#include <cstdint>
#include <mutex>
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

// A pinned peer, loaded from the federation_peers table (admin-approved
// pairings and TOFU social pins) — mutable at runtime through
// pin_peer/unpin_peer when an admin approves a pairing or revokes one.
struct friend_pin {
    std::string domain;
    std::string pair;           // "client" (we dial out) | "server" (peer dials us)
    std::string mode{"social"}; // "paired" (admin approved) | "social" (TOFU pin)
    std::string public_key_b64; // raw ed25519 public key, base64
    std::string fingerprint;    // short sha256 hex of the raw key
};

// This server's federation identity. Construct once at boot; shared into the
// http server (request verification + response signing) and the client loop.
class instance final : public http::federation_hooks {
  public:
    // Loads (or generates) the instance keypair under the storage root and
    // takes the peer keys as raw-key base64 pins — the DB-backed pairing
    // path (peers were loaded from federation_peers). The tag keeps
    // optional::emplace unambiguous against future overloads.
    struct from_pins_t {
        explicit from_pins_t() = default;
    };
    static constexpr from_pins_t from_pins{};
    explicit instance(from_pins_t, const std::string& storage_root, std::string domain,
                      std::vector<friend_pin> peers);

    const std::string& domain() const { return domain_; }
    const std::string& fingerprint() const { return fingerprint_; }
    const std::string& public_key_b64() const { return public_key_b64_; }
    // A snapshot of the pinned peers (copy under the pin mutex).
    std::vector<friend_pin> friends() const;
    std::optional<friend_pin> friend_by_domain(std::string_view domain) const;

    // Runtime pin management (admin approve/revoke): safe against the http
    // server verifying requests concurrently.
    void pin_peer(const friend_pin& pin);
    void unpin_peer(std::string_view domain);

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

    // Verify a request against an explicit pin rather than the pinned list —
    // the pre-pairing endpoints (pair/request, pair/status) are signed by a
    // key that is not pinned yet; the pin comes from the pending request row
    // and the admin's approve decision is the trust act on it.
    std::optional<friend_pin> verify_request_with(const http::request& req, std::int64_t now,
                                                  const friend_pin& claimed);

  private:
    std::string domain_;
    std::string fingerprint_;
    std::string public_key_b64_;
    std::string private_key_pem_;
    mutable std::mutex peers_mutex_;
    std::vector<friend_pin> friends_;
    // Replay cache: nonces seen per domain within the timestamp window.
    std::vector<std::pair<std::string, std::string>> seen_;
    std::size_t seen_cursor_ = 0;
};

// ---- endpoints (wired under /federation/v1, all signed) ----------------------
//
// GET  /federation/v1/ping                      handshake + identity probe
// GET  /federation/v1/directory/{username}      chat public key of one local
//                                               user — never a listing; remote
//                                               discovery discloses the two
//                                               domains and the one searched
//                                               name, nothing else
// GET  /federation/v1/updates?after=<seq>       my outbox for the friend
// POST /federation/v1/ingest                    friend pushes its outbox events
// POST /federation/v1/pair/request              admin-initiated pairing (the
//                                               signature is verified inline
//                                               against the claimed key, not a
//                                               pinned friend — the approve
//                                               click is the trust act)
// GET  /federation/v1/pair/status               pending/approved/denied for the
//                                               requesting domain; approved
//                                               carries our public key
// POST /federation/v1/pair/revoke               signed revocation notice: the
//                                               sender unpins us on its side,
//                                               so both sides converge
// POST /federation/v1/social/introduce          first-contact friend request
//                                               (TOFU): inline-verified like
//                                               pair/request; the peer pins us
//                                               as mode='social' and stores the
//                                               pending friendship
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

// The requester-side pairing loop: polls pending outbound pair requests
// until approved (15 s cadence), then pins the peer from the payload.
net::awaitable<void> pairing_loop(net::io_context& io, instance& fed, db::pool& pool,
                                  std::shared_ptr<net::steady_timer> clock);

// One signed call to a friend. Opportunistic TLS: certificate errors ignored,
// the signature is the identity. Throws http_error on unreachable/failed.
net::awaitable<http::json::value> call(const net::any_io_executor& ex, const instance& fed,
                                       const friend_pin& friend_, std::string_view method,
                                       std::string_view target, const http::json::value& body = {});

// Signed raw call with verbatim status passthrough — the cross-federation
// space proxy forwards a user's request and relays the origin's response
// (status, content type, body) unchanged. Unlike call(), 4xx/5xx do not
// throw; the caller decides. Response signature is still verified.
struct federation_response {
    int status{};
    std::string content_type;
    std::string body;
};
net::awaitable<federation_response>
raw_call(const net::any_io_executor& ex, const instance& fed, const friend_pin& peer,
         std::string_view method, std::string_view target, std::string_view body,
         const std::vector<std::pair<std::string, std::string>>& extra_headers = {},
         std::size_t body_limit = 16 * 1024 * 1024);

// Signed json call for the pre-pairing window: the peer verifies our
// signature against the pending pair request; the response cannot be
// signature-verified (no pinned key yet) — trust comes from the approval.
net::awaitable<http::json::value> pair_call(const net::any_io_executor& ex, const instance& fed,
                                            std::string_view peer_domain, std::string_view method,
                                            std::string_view target,
                                            const http::json::value& body = {});

// First-contact friend request to a server we have no pin for (TOFU): the
// introduce carries our instance key plus the requesting user's chat key,
// so the peer pins us on sight over its TLS and answers with the ONLY
// disclosure — whether the one named user exists, their chat key, and the
// peer's own instance key so we can pin it back. The requester's chat key
// lands with their shadow, or conversations with the new friend could never
// wrap for them. Throws on unreachable/unwilling peers.
struct introduce_answer {
    bool found{false};
    std::string public_key;      // the peer's instance key (raw base64)
    std::string target_chat_key; // the named user's ECDH public key
};
net::awaitable<introduce_answer> introduce_call(const net::any_io_executor& ex, const instance& fed,
                                                std::string_view peer_domain,
                                                std::string_view requester_handle,
                                                std::string_view target_username,
                                                std::string_view requester_chat_key);

// Short sha256 hex of a raw-key base64 string — the pairing fingerprint.
std::string peer_fingerprint(const std::string& public_key_b64);

// ---- admin federation API (request/approve/deny/peers/revoke) ------------------
void wire_federation_admin(http::router& routes, db::pool& pool, instance& fed);

} // namespace ether::fed
