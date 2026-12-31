#pragma once

// Federation v1 — signed peer channel. SSH-model trust: the remote PUBLIC ed25519 key is
// pinned (admin pair or TOFU); opp TLS works because requests AND responses are signed.

#include <atomic>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/steady_timer.hpp>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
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

// A pinned peer from federation_peers (admin pairing or TOFU social pin), mutable at runtime
// through pin_peer/unpin_peer as admins approve or revoke pairings.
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
    // Loads (or generates) the instance keypair under the storage root; peers arrive as
    // raw-key base64 pins from federation_peers. The tag keeps optional::emplace unambiguous.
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

    // The replication loop's clock, attached at boot. kick() wakes the loop
    // so a freshly appended outbox row (call signaling) ships without waiting
    // out the poll; shutdown() marks the next wake as final.
    void attach_clock(const std::shared_ptr<net::steady_timer>& clock);
    void kick();
    void shutdown();
    [[nodiscard]] bool stopping() const { return stopping_.load(); }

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

    // Returns the pinned friend, or nullopt on any failure (bad headers, stale timestamp,
    // unknown key, bad signature, replayed nonce, wrong recipient). `now` is test-injectable.
    std::optional<friend_pin> verify_request(const http::request& req, std::int64_t now);
    bool verify_response(const http::response_base& res, const friend_pin& friend_,
                         std::string_view request_nonce) const;

    // federation_hooks — the http server calls these on /federation/v1/*.
    std::optional<std::string> verify_request(const http::request& req) override;
    void sign_response(http::response_base& res, std::string_view request_nonce) override;

    // Verify a request against an explicit pin: pre-pairing endpoints (pair/request,
    // pair/status) sign with a not-yet-pinned key — the admin's approve click is the trust act.
    std::optional<friend_pin> verify_request_with(const http::request& req, std::int64_t now,
                                                  const friend_pin& claimed);

  private:
    std::string domain_;
    std::string fingerprint_;
    std::string public_key_b64_;
    std::string private_key_pem_;
    mutable std::mutex peers_mutex_;
    std::vector<friend_pin> friends_;
    // Replay cache: nonces seen per peer domain within the timestamp window. Ringed per
    // peer — one shared ring would let a peer flood its own valid nonces to evict another
    // peer's entries and replay its traffic.
    std::map<std::string, std::deque<std::string>> seen_;
    std::weak_ptr<net::steady_timer> clock_;
    std::atomic<bool> stopping_{false};
};

// ---- endpoints (wired under /federation/v1, all signature-gated) --------------
// ping, chat-key directory, outbox pull + ingest, pairing, TOFU introduce (inline-verified).
void wire_federation_routes(http::router& routes, db::pool& pool, instance& fed);

// ---- replication plumbing (DB side, no crypto) -------------------------------

// Appends one event destined for a friend's mirror.
net::awaitable<void> outbox_append(db::pool& pool, std::string_view domain, std::string_view kind,
                                   const http::json::value& payload);

// Applies a batch of the friend's outbox events (the applier is symmetric: mirror or home side).
// Principals: (username, domain), mine/empty = local, else shadow on demand; emitter = origin.
net::awaitable<void> apply_events(db::pool& pool, std::string_view my_domain,
                                  std::string_view emitter_domain, const http::json::value& events);

// ---- client role -------------------------------------------------------------

// The pair=client loop: push my pending outbox, pull the friend's, apply, advance cursors.
// Backs off; never throws. The caller owns `clock` — cancelling it stops the loop on shutdown.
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

// Signed raw call with verbatim status passthrough for the cross-federation space proxy:
// unlike call(), 4xx/5xx do not throw (the caller decides); the response signature is verified.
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

// Signed json call for the pre-pairing window: the peer verifies our signature against the
// pending request; the response cannot be signature-verified — trust comes from the approval.
net::awaitable<http::json::value> pair_call(const net::any_io_executor& ex, const instance& fed,
                                            std::string_view peer_domain, std::string_view method,
                                            std::string_view target,
                                            const http::json::value& body = {});

// First-contact friend request to an unpinned server (TOFU): carries our instance key
// plus the requester's chat key; the uniform answer never reveals whether the target exists.
struct introduce_answer {
    // false only from a peer on the older wire format, whose miss said so outright.
    bool found{true};
    std::string public_key;  // the peer's instance key (raw base64)
    std::string fingerprint; // short sha256 hex of that key
};
// Reads either wire format: the uniform {"queued", "public_key", "fingerprint"} and the
// older {"found": bool, ...}. Throws http_error(502) for an answer with no key to pin.
introduce_answer parse_introduce_answer(const http::json::object& answer);
net::awaitable<introduce_answer> introduce_call(const net::any_io_executor& ex, const instance& fed,
                                                std::string_view peer_domain,
                                                std::string_view requester_handle,
                                                std::string_view target_username,
                                                std::string_view requester_chat_key);

// Short sha256 hex of a raw-key base64 string — the pairing fingerprint.
std::string peer_fingerprint(const std::string& public_key_b64);

// Hostname-alphabet shape check for peer domains; dial-out paths must call it
// before any round trip so user-supplied handles cannot point at arbitrary hosts.
bool plausible_domain(std::string_view domain);

// ---- admin federation API (request/approve/deny/peers/revoke) ------------------
void wire_federation_admin(http::router& routes, db::pool& pool, instance& fed);

} // namespace ether::fed
