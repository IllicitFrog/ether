// Federation v1: instance-key crypto, the signed-request middleware on a live server (ping
// handshake + replay rejection), and the applier's shadow-principal resolution.

#include <boost/asio.hpp>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <fstream>
#include <thread>

#include <boost/json.hpp>
#include <ether/auth/sessions.hpp>
#include <ether/http/problem.hpp>
#include <ether/http/server.hpp>
#include <ether/sync/federation.hpp>
#include <ether/sync/notifier.hpp>
#include <ether/sync/repo.hpp>

#include "native_support.hpp"
#include "support.hpp"

namespace {

namespace net = boost::asio;
namespace beast = boost::beast;
namespace http = boost::beast::http;
using ether::test::body_request;
using ether::test::body_response;

body_response fetch(int port, const body_request& req) {
    net::io_context io;
    beast::tcp_stream stream{io};
    stream.connect(net::ip::tcp::resolver{io}.resolve("127.0.0.1", std::to_string(port)));
    http::write(stream, req);
    beast::flat_buffer buffer;
    body_response res;
    http::read(stream, buffer, res);
    boost::system::error_code ec;
    stream.socket().shutdown(net::ip::tcp::socket::shutdown_both, ec);
    return res;
}

// A pin built straight from a live instance's exposed public key — the
// DB-backed pairing path (peers arrive as raw-key base64 pins).
ether::fed::friend_pin pin_of(const ether::fed::instance& peer, std::string_view pair) {
    return ether::fed::friend_pin{.domain = peer.domain(),
                                  .pair = std::string{pair},
                                  .public_key_b64 = peer.public_key_b64(),
                                  .fingerprint =
                                      ether::fed::peer_fingerprint(peer.public_key_b64())};
}

// Instance over a temp storage root with optional pre-pinned peers.
ether::fed::instance make_instance(const std::filesystem::path& root, std::string domain,
                                   std::vector<ether::fed::friend_pin> pins = {}) {
    return ether::fed::instance{ether::fed::instance::from_pins, root.string(), std::move(domain),
                                std::move(pins)};
}

std::int64_t now_seconds() {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

http::request<http::string_body> signed_request(const ether::fed::instance& b,
                                                const std::string& body) {
    const auto headers = b.sign_request("GET", "/federation/v1/ping", body, "a.ca");
    http::request<http::string_body> req{http::verb::get, "/federation/v1/ping", 11};
    req.set("X-Ether-Key", headers.key);
    req.set("X-Ether-Timestamp", headers.timestamp);
    req.set("X-Ether-Nonce", headers.nonce);
    req.set("X-Ether-Signature", headers.signature);
    req.body() = body;
    req.prepare_payload();
    return req;
}

} // namespace

TEST_CASE("federation instance keys and signatures", "[fed]") {
    ether::test::temp_dir a_keys{"ether-fed-a-"};
    ether::test::temp_dir b_keys{"ether-fed-b-"};

    SECTION("keys are generated once; fingerprints are stable; pub half exists") {
        ether::fed::instance first = make_instance(a_keys.path, "a.ca");
        ether::fed::instance second = make_instance(a_keys.path, "a.ca");
        CHECK(second.fingerprint() == first.fingerprint());
        CHECK(first.fingerprint().find(':') != std::string::npos);
        std::ifstream pub{(a_keys.path / "instance.pub").string()};
        CHECK(pub.good());
    }

    SECTION("pinned request verifies; tamper, replay, stale, unknown fail") {
        ether::fed::instance a = make_instance(a_keys.path, "a.ca");
        ether::fed::instance b = make_instance(b_keys.path, "b.ca");

        const auto now = now_seconds();

        // Unsigned: rejected outright.
        http::request<http::string_body> bare{http::verb::get, "/federation/v1/ping", 11};
        CHECK(a.verify_request(bare, now).has_value() == false);

        // Before pinning, even a valid signature from b is an unknown key.
        auto once = signed_request(b, "");
        CHECK(a.verify_request(once, now).has_value() == false);

        auto pinned = make_instance(a_keys.path, "a.ca", {pin_of(b, "client")});
        const auto good = pinned.verify_request(once, now);
        REQUIRE(good.has_value());
        CHECK(good->domain == "b.ca");

        // Replay: the exact same request again inside the window.
        CHECK(pinned.verify_request(once, now).has_value() == false);

        // Tampered body: the signature covers the body hash.
        {
            auto req = signed_request(b, "");
            req.body() = "tampered";
            CHECK(pinned.verify_request(req, now).has_value() == false);
        }
        // Stale timestamp: outside the ±30s window.
        {
            auto req = signed_request(b, "");
            req.set("X-Ether-Timestamp", std::to_string(now - 300));
            CHECK(pinned.verify_request(req, now).has_value() == false);
        }
        // A signature made for a DIFFERENT recipient must not verify here — without recipient
        // binding, a friend could replay a captured request at a third server.
        {
            const auto wrong = pinned.sign_request("GET", "/federation/v1/ping", "", "other.ca");
            http::request<http::string_body> req{http::verb::get, "/federation/v1/ping", 11};
            req.set("X-Ether-Key", wrong.key);
            req.set("X-Ether-Timestamp", wrong.timestamp);
            req.set("X-Ether-Nonce", wrong.nonce);
            req.set("X-Ether-Signature", wrong.signature);
            CHECK(pinned.verify_request(req, now).has_value() == false);
        }
    }

    SECTION("responses sign and verify against the pin of the signer") {
        // a exists first so b can pin a's public half: the response is
        // signed by a, so the verifier needs A's key.
        ether::fed::instance a = make_instance(a_keys.path, "a.ca");
        ether::fed::instance b = make_instance(b_keys.path, "b.ca", {pin_of(a, "server")});
        auto pinned = make_instance(a_keys.path, "a.ca", {pin_of(b, "client")});

        const auto a_pin = b.friend_by_domain("a.ca");
        REQUIRE(a_pin.has_value());
        CHECK(a_pin->fingerprint == pinned.fingerprint());

        http::response<http::string_body> res{http::status::ok, 11};
        res.body() = R"({"domain":"a.ca"})";
        res.prepare_payload();
        pinned.sign_response(res, "thenonce");
        CHECK(b.verify_response(res, *a_pin, "thenonce"));

        res.body() = R"({"domain":"a.ca.tampered"})";
        res.prepare_payload();
        CHECK(b.verify_response(res, *a_pin, "thenonce") == false);
    }
}

TEST_CASE("introduce answers parse on both wire formats", "[fed]") {
    // The uniform answer: whether the target exists is the directory's business.
    const auto uniform = ether::fed::parse_introduce_answer(boost::json::parse(R"({"queued":true,
        "domain":"b.ca","public_key":"rOA=","fingerprint":"cafe01"})")
                                                                .as_object());
    CHECK(uniform.found);
    CHECK(uniform.public_key == "rOA=");
    CHECK(uniform.fingerprint == "cafe01");

    // A peer on the older format states a miss outright: nobody to pin, a clean 404.
    const auto miss =
        ether::fed::parse_introduce_answer(boost::json::parse(R"({"found":false})").as_object());
    CHECK_FALSE(miss.found);

    // Its hit carries the same two fields under the extras.
    const auto hit = ether::fed::parse_introduce_answer(
        boost::json::parse(R"({"found":true,"domain":"b.ca","public_key":"rOA=",
            "fingerprint":"cafe01","target":"bob","target_chat_key":"BC=="})")
            .as_object());
    CHECK(hit.found);
    CHECK(hit.public_key == "rOA=");
    CHECK(hit.fingerprint == "cafe01");

    // An answer with no key to pin is a peer problem (502), never a 500 from a
    // thrown JSON lookup.
    CHECK_THROWS_AS(
        ether::fed::parse_introduce_answer(boost::json::parse(R"({"queued":true})").as_object()),
        ether::http::http_error);
}

TEST_CASE("federation middleware on a live server", "[fed]") {
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.migrate(ether::db::embedded_migrations()));
    ether::test::run(pool.exec("TRUNCATE users, spaces, conversations, conversation_members, "
                               "messages, chat_identities, conversation_keys, notifications, "
                               "friendships, federation_peers, federation_pair_requests, "
                               "federation_outbox, federation_state CASCADE"));
    ether::test::temp_dir a_keys{"ether-fed-srv-"};
    ether::test::temp_dir b_keys{"ether-fed-b-srv-"};
    ether::fed::instance a = make_instance(a_keys.path, "a.ca");
    ether::fed::instance b = make_instance(b_keys.path, "b.ca", {pin_of(a, "server")});
    auto pinned = make_instance(a_keys.path, "a.ca", {pin_of(b, "client")});

    net::io_context io;
    ether::http::router routes;
    ether::http::registry metrics;
    ether::fed::wire_federation_routes(routes, pool, pinned);
    ether::fed::wire_federation_admin(routes, pool, pinned);
    ether::http::server server{io,      {"127.0.0.1", 0}, routes,  metrics, std::nullopt, nullptr,
                               nullptr, 1024 * 1024,      nullptr, {},      &pinned};
    server.start();
    const auto port = server.port();
    auto guard = net::make_work_guard(io);
    struct joiner {
        std::thread t;
        ~joiner() {
            if (t.joinable())
                t.join();
        }
    } runner{std::thread{[&] { io.run(); }}};

    SECTION("unsigned requests are rejected with a signed 401") {
        http::request<http::string_body> bare{http::verb::get, "/federation/v1/ping", 11};
        bare.set(http::field::host, "127.0.0.1");
        const auto res = fetch(port, bare);
        CHECK(res.result_int() == 401);
        // Even the rejection is signed, so the friend can authenticate it:
        // the signature binds the STATUS, so parse it back as a 401.
        const auto a_pin = b.friend_by_domain("a.ca");
        REQUIRE(a_pin.has_value());
        http::response<http::string_body> parsed{http::status::unauthorized, 11};
        parsed.body() = res.body();
        parsed.set("X-Ether-Signature", res["X-Ether-Signature"]);
        CHECK(b.verify_response(parsed, *a_pin, ""));
    }

    // The router matches the percent-decoded path with empty segments collapsed, so each of
    // these spellings serves the same route — none may reach a handler without a signature.
    SECTION("non-canonical path spellings cannot skip the signature gate") {
        for (const std::string& target :
             {std::string{"//federation/v1/ping"}, std::string{"/federation/v1%2Fping"},
              std::string{"/%66ederation/v1/ping"}}) {
            http::request<http::string_body> bare{http::verb::get, target, 11};
            bare.set(http::field::host, "127.0.0.1");
            const auto res = fetch(port, bare);
            INFO("target: " << target);
            CHECK(res.result_int() == 401);
        }
    }

    SECTION("a signed ping handshakes; the response verifies; replay dies") {
        auto req = signed_request(b, "");
        req.set(http::field::host, "127.0.0.1");
        const auto res = fetch(port, req);
        REQUIRE(res.result_int() == 200);
        CHECK(res.body().find("a.ca") != std::string::npos);
        CHECK(res.find("X-Ether-Signature") != res.end());

        // The replayed request (same nonce) is now rejected: the server's
        // nonce cache holds it for the timestamp window.
        const auto again = fetch(port, req);
        CHECK(again.result_int() == 401);
    }

    // The outbox is a PER-FRIEND queue: a pull returns only the caller's rows and prunes only
    // rows actually handed over — else a hub's spokes read and delete each other's events.
    SECTION("/updates serves only the verified sender's rows and prunes on ack") {
        ether::test::run(pool.query(
            "INSERT INTO federation_outbox (domain, kind, payload) VALUES "
            "('b.ca', 'message', '{}'), ('b.ca', 'message', '{}'), ('c.ca', 'message', '{}')"));
        // Sign the target the request will actually carry.
        const auto pull = [&](const std::string& target) {
            const auto headers = b.sign_request("GET", target, "", "a.ca");
            http::request<http::string_body> req{http::verb::get, target, 11};
            req.set("X-Ether-Key", headers.key);
            req.set("X-Ether-Timestamp", headers.timestamp);
            req.set("X-Ether-Nonce", headers.nonce);
            req.set("X-Ether-Signature", headers.signature);
            req.set(http::field::host, "127.0.0.1");
            return fetch(port, req);
        };
        const auto res = pull("/federation/v1/updates?after=0");
        REQUIRE(res.result_int() == 200);
        const auto body = boost::json::parse(res.body()).as_object();
        const auto& events = body.at("events").as_array();
        REQUIRE(events.size() == 2);
        const std::string acked_through{body.at("next_cursor").as_string()};
        // Nothing is pruned on handover: the cursor is the ack, and a
        // response that never landed must leave every row pullable again.
        const auto left =
            ether::test::run(pool.query("SELECT domain, count(*)::int::text FROM federation_outbox "
                                        "GROUP BY domain ORDER BY domain"));
        REQUIRE(left.rows.size() == 2);
        CHECK(*left.rows[0].cells[0] == "b.ca");
        CHECK(*left.rows[0].cells[1] == "2");
        CHECK(*left.rows[1].cells[0] == "c.ca");
        const auto redelivered = pull("/federation/v1/updates?after=0");
        REQUIRE(boost::json::parse(redelivered.body()).as_object().at("events").as_array().size() ==
                2);
        // Acking through the returned cursor retires exactly those rows — the sequence moves
        // between runs, so only the response's own cursor is the honest ack value.
        const auto acked = pull("/federation/v1/updates?after=" + acked_through);
        REQUIRE(boost::json::parse(acked.body()).as_object().at("events").as_array().size() == 0);
        const auto after_ack = ether::test::run(pool.query("SELECT count(*) FROM federation_outbox "
                                                           "WHERE domain = 'b.ca'"));
        CHECK(std::stoi(*after_ack.rows[0].cells[0]) == 0);
        ether::test::run(pool.exec("DELETE FROM federation_outbox"));
    }

    // First contact with a server we have no pin for: the pair request is verified inline
    // against the claimed key and lands for the admin; the poll flips once approve pins it.
    SECTION("pairing handshake: request lands, status reflects approval") {
        ether::test::temp_dir c_keys{"ether-fed-c-srv-"};
        ether::fed::instance c = make_instance(c_keys.path, "c.ca");
        const std::string body =
            R"({"domain":"c.ca","public_key":")" + c.public_key_b64() + R"("})";
        const auto headers = c.sign_request("POST", "/federation/v1/pair/request", body, "a.ca");
        http::request<http::string_body> req{http::verb::post, "/federation/v1/pair/request", 11};
        req.set("X-Ether-Key", headers.key);
        req.set("X-Ether-Timestamp", headers.timestamp);
        req.set("X-Ether-Nonce", headers.nonce);
        req.set("X-Ether-Signature", headers.signature);
        req.set(http::field::host, "127.0.0.1");
        req.body() = body;
        req.prepare_payload();
        // We asked c.ca first (our own outbound row); their ask lands on top of it and must
        // flip inbound — one ask at a time, only the receiver approves, nothing auto-pairs.
        ether::test::run(pool.query("INSERT INTO federation_pair_requests (domain, state, "
                                    "outbound) VALUES ('c.ca', 'pending', true)"));
        const auto res = fetch(port, req);
        REQUIRE(res.result_int() == 200);
        CHECK(boost::json::parse(res.body()).as_object().at("state").as_string() == "pending");

        auto row = ether::test::run(
            pool.query("SELECT state, outbound::int::text, (public_key IS NOT NULL)::int::text "
                       "FROM federation_pair_requests WHERE domain = 'c.ca'"));
        REQUIRE(row.rows.size() == 1);
        CHECK(*row.rows[0].cells[0] == "pending");
        CHECK(*row.rows[0].cells[1] == "0"); // flipped inbound by their landing
        CHECK(*row.rows[0].cells[2] == "1"); // the requester's key arrived

        // The status poll signs FRESH against the row's stored key (the nonce cache would
        // rightly reject a replay) and flips once a peers row — the approve click — exists.
        const auto signed_status = [&] {
            const auto sig = c.sign_request("GET", "/federation/v1/pair/status", "", "a.ca");
            http::request<http::string_body> out{http::verb::get, "/federation/v1/pair/status", 11};
            out.set("X-Ether-Key", sig.key);
            out.set("X-Ether-Timestamp", sig.timestamp);
            out.set("X-Ether-Nonce", sig.nonce);
            out.set("X-Ether-Signature", sig.signature);
            out.set(http::field::host, "127.0.0.1");
            return out;
        };
        CHECK(boost::json::parse(fetch(port, signed_status()).body())
                  .as_object()
                  .at("state")
                  .as_string() == "pending");

        // The admin's approve click, in full: the peers row AND the running
        // instance's pin (the route does exactly these two writes).
        ether::test::run(pool.query("INSERT INTO federation_peers (domain, public_key, pair, mode) "
                                    "VALUES ('c.ca', $1, 'server', 'paired')",
                                    {c.public_key_b64()}));
        pinned.pin_peer(ether::fed::friend_pin{
            .domain = "c.ca",
            .pair = "server",
            .mode = "paired",
            .public_key_b64 = c.public_key_b64(),
            .fingerprint = ether::fed::peer_fingerprint(c.public_key_b64())});
        const auto approved = fetch(port, signed_status());
        REQUIRE(approved.result_int() == 200);
        const auto answer = boost::json::parse(approved.body()).as_object();
        CHECK(answer.at("state").as_string() == "approved");
        CHECK(answer.at("public_key").as_string() == pinned.public_key_b64());

        // A withdrawn ask: the peer's admin cancels after we approved. The signed withdraw —
        // verified against the landed key — retires the row AND severs the pairing.
        const std::string withdraw_body = R"({"domain":"c.ca"})";
        const auto wsig =
            c.sign_request("POST", "/federation/v1/pair/withdraw", withdraw_body, "a.ca");
        http::request<http::string_body> wreq{http::verb::post, "/federation/v1/pair/withdraw", 11};
        wreq.set("X-Ether-Key", wsig.key);
        wreq.set("X-Ether-Timestamp", wsig.timestamp);
        wreq.set("X-Ether-Nonce", wsig.nonce);
        wreq.set("X-Ether-Signature", wsig.signature);
        wreq.set(http::field::host, "127.0.0.1");
        wreq.body() = withdraw_body;
        wreq.prepare_payload();
        REQUIRE(fetch(port, wreq).result_int() == 200);
        auto after =
            ether::test::run(pool.query("SELECT state, (public_key IS NOT NULL)::int::text FROM "
                                        "federation_pair_requests WHERE domain = 'c.ca'"));
        REQUIRE(after.rows.size() == 1);
        CHECK(*after.rows[0].cells[0] == "denied");
        CHECK(*after.rows[0].cells[1] == "1"); // the key record stays for audit
        auto severed = ether::test::run(pool.query("SELECT count(*)::text FROM federation_peers"));
        CHECK(*severed.rows[0].cells[0] == "0");
        // The pin went with the pairing: a fresh poll now answers denied —
        // the same answer that retires the waiting row on their side.
        CHECK(boost::json::parse(fetch(port, signed_status()).body())
                  .as_object()
                  .at("state")
                  .as_string() == "denied");
    }

    SECTION("deny after approve severs the pairing and forgets the sync state") {
        // A lived-in pairing's cursor row: the deny's sever must take it with the pin, so a
        // later re-pair (or a peer whose database was rebuilt, resetting its outbox sequence)
        // resyncs from zero instead of silently skipping events below a stale cursor.
        ether::test::run(
            pool.query("INSERT INTO federation_state (domain, pull_cursor, push_cursor) "
                       "VALUES ('d.invalid', 40, 12)"));
        ether::test::temp_dir d_keys{"ether-fed-d-srv-"};
        ether::fed::instance d = make_instance(d_keys.path, "d.invalid");
        const std::string body =
            R"({"domain":"d.invalid","public_key":")" + d.public_key_b64() + R"("})";
        const auto headers = d.sign_request("POST", "/federation/v1/pair/request", body, "a.ca");
        http::request<http::string_body> ask{http::verb::post, "/federation/v1/pair/request", 11};
        ask.set("X-Ether-Key", headers.key);
        ask.set("X-Ether-Timestamp", headers.timestamp);
        ask.set("X-Ether-Nonce", headers.nonce);
        ask.set("X-Ether-Signature", headers.signature);
        ask.set(http::field::host, "127.0.0.1");
        ask.body() = body;
        ask.prepare_payload();
        REQUIRE(fetch(port, ask).result_int() == 200);

        // The admin's approve click, then the deny of the now-approved row: the deny must
        // behave as a revoke — unpin, clear the peers row and the sync cursors — or the
        // pair halves (their side pinned, ours not, or the reverse). The sever notice to
        // d.invalid cannot dial and is swallowed by design.
        const auto id_rows = ether::test::run(
            pool.query("SELECT id::text FROM federation_pair_requests WHERE domain = 'd.invalid'"));
        REQUIRE(id_rows.rows.size() == 1);
        ether::test::run(pool.query("INSERT INTO users (username, domain, pass_hash, role) "
                                    "VALUES ('root', '', 'x', 'admin')"));
        const auto token = ether::test::run(ether::auth::issue_session(
            pool,
            *ether::test::run(
                 pool.query("SELECT id::text FROM users WHERE username = 'root' AND role = 'admin' "
                            "AND domain = ''"))
                 .rows[0]
                 .cells[0],
            std::chrono::seconds{3600}));
        const auto admin = [&](const std::string& target) {
            http::request<http::string_body> req{http::verb::post, target, 11};
            req.set("Authorization", "Bearer " + token);
            req.set(http::field::host, "127.0.0.1");
            return req;
        };
        REQUIRE(fetch(port, admin("/api/v1/admin/federation/requests/" + *id_rows.rows[0].cells[0] +
                                  "/approve"))
                    .result_int() == 200);
        auto peers = ether::test::run(
            pool.query("SELECT count(*)::text FROM federation_peers WHERE domain = 'd.invalid'"));
        REQUIRE(std::stoi(*peers.rows[0].cells[0]) == 1);
        CHECK(pinned.friend_by_domain("d.invalid").has_value());
        REQUIRE(fetch(port, admin("/api/v1/admin/federation/requests/" + *id_rows.rows[0].cells[0] +
                                  "/deny"))
                    .result_int() == 200);
        peers = ether::test::run(
            pool.query("SELECT count(*)::text FROM federation_peers WHERE domain = 'd.invalid'"));
        CHECK(std::stoi(*peers.rows[0].cells[0]) == 0);
        CHECK(!pinned.friend_by_domain("d.invalid").has_value());
        auto state = ether::test::run(
            pool.query("SELECT count(*)::text FROM federation_state WHERE domain = 'd.invalid'"));
        CHECK(std::stoi(*state.rows[0].cells[0]) == 0);
        auto row_state = ether::test::run(
            pool.query("SELECT state FROM federation_pair_requests WHERE domain = 'd.invalid'"));
        REQUIRE(row_state.rows.size() == 1);
        CHECK(*row_state.rows[0].cells[0] == "denied");
    }

    // The bulk directory is gone by design: a signed request for the whole
    // user listing must find no route.
    SECTION("no bulk directory endpoint exists") {
        const auto headers = b.sign_request("GET", "/federation/v1/directory", "", "a.ca");
        http::request<http::string_body> req{http::verb::get, "/federation/v1/directory", 11};
        req.set("X-Ether-Key", headers.key);
        req.set("X-Ether-Timestamp", headers.timestamp);
        req.set("X-Ether-Nonce", headers.nonce);
        req.set("X-Ether-Signature", headers.signature);
        req.set(http::field::host, "127.0.0.1");
        CHECK(fetch(port, req).result_int() == 404);
    }

    // TOFU: a friend request from an unpinned server. The introduce is verified inline, pins
    // the sender 'social', stores the pending friendship, and answers uniformly — the body
    // never says whether the target exists, so the endpoint is no username oracle.
    SECTION("social introduce pins the sender and answers uniformly") {
        ether::test::run(pool.query("INSERT INTO users (username, domain, pass_hash) "
                                    "VALUES ('alice', '', 'x')"));
        ether::test::run(pool.query(
            "INSERT INTO chat_identities (user_id, public_key) "
            "SELECT id, 'alice-ecdh-public' FROM users WHERE username = 'alice' AND domain = ''"));

        // Fresh signature per send: the nonce cache would rightly refuse a replay.
        const auto introduce = [&](const std::string& body) {
            const auto headers =
                b.sign_request("POST", "/federation/v1/social/introduce", body, "a.ca");
            http::request<http::string_body> req{http::verb::post,
                                                 "/federation/v1/social/introduce", 11};
            req.set("X-Ether-Key", headers.key);
            req.set("X-Ether-Timestamp", headers.timestamp);
            req.set("X-Ether-Nonce", headers.nonce);
            req.set("X-Ether-Signature", headers.signature);
            req.set(http::field::host, "127.0.0.1");
            req.body() = body;
            req.prepare_payload();
            return req;
        };

        // The requester's chat key rides the introduce: the shadow must be wrappable from the
        // moment the friendship lands, or every conversation wedges on key coverage.
        const std::string body = R"({"requester":"bob@b.ca","target":"alice","public_key":")" +
                                 b.public_key_b64() + R"(","chat_key":")" +
                                 std::string{ether::test::kSpkiA} + R"("})";
        const auto res = fetch(port, introduce(body));
        REQUIRE(res.result_int() == 200);
        const auto answer = boost::json::parse(res.body()).as_object();
        CHECK(answer.at("queued").as_bool() == true);
        CHECK(answer.at("domain").as_string() == "a.ca");
        CHECK(answer.at("public_key").as_string() == pinned.public_key_b64());
        CHECK(answer.at("fingerprint").as_string() == pinned.fingerprint());
        auto bob_key = ether::test::run(
            pool.query("SELECT i.public_key FROM chat_identities i JOIN users u ON u.id = "
                       "i.user_id WHERE u.username = 'bob' AND u.domain = 'b.ca'"));
        REQUIRE(bob_key.rows.size() == 1);
        CHECK(*bob_key.rows[0].cells[0] == ether::test::kSpkiA);

        // The sender's domain is TOFU-pinned as a social contact.
        auto peer = ether::test::run(pool.query("SELECT mode FROM federation_peers "
                                                "WHERE domain = 'b.ca'"));
        REQUIRE(peer.rows.size() == 1);
        CHECK(*peer.rows[0].cells[0] == "social");

        // A different key may not re-introduce over a pin it does not hold — claiming a victim
        // domain once overwrote the pin (paired peers included) and inherited its channel.
        ether::test::temp_dir e_keys{"ether-fed-e-"};
        ether::fed::instance attacker = make_instance(e_keys.path, "e.ca");
        const std::string hijack_body =
            R"({"requester":"bob@b.ca","target":"alice","public_key":")" +
            attacker.public_key_b64() + R"("})";
        const auto hijack_headers =
            attacker.sign_request("POST", "/federation/v1/social/introduce", hijack_body, "a.ca");
        http::request<http::string_body> hijack{http::verb::post, "/federation/v1/social/introduce",
                                                11};
        hijack.set("X-Ether-Key", hijack_headers.key);
        hijack.set("X-Ether-Timestamp", hijack_headers.timestamp);
        hijack.set("X-Ether-Nonce", hijack_headers.nonce);
        hijack.set("X-Ether-Signature", hijack_headers.signature);
        hijack.set(http::field::host, "127.0.0.1");
        hijack.body() = hijack_body;
        hijack.prepare_payload();
        CHECK(fetch(port, hijack).result_int() == 409);
        auto pin_key = ether::test::run(pool.query("SELECT public_key FROM federation_peers "
                                                   "WHERE domain = 'b.ca'"));
        REQUIRE(pin_key.rows.size() == 1);
        CHECK(*pin_key.rows[0].cells[0] == b.public_key_b64());

        // The pending row in the receiver's orientation, plus the pull.
        auto rows = ether::test::run(
            pool.query("SELECT f.state, (SELECT domain FROM users WHERE id = f.requester), "
                       "(SELECT username FROM users WHERE id = f.addressee) FROM friendships f"));
        REQUIRE(rows.rows.size() == 1);
        CHECK(*rows.rows[0].cells[0] == "pending");
        CHECK(*rows.rows[0].cells[1] == "b.ca");
        CHECK(*rows.rows[0].cells[2] == "alice");
        auto notes =
            ether::test::run(pool.query("SELECT title FROM notifications WHERE kind = 'friend'"));
        REQUIRE(notes.rows.size() == 1);
        CHECK(*notes.rows[0].cells[0] == "bob sent you a friend request");

        // An identical re-send changes nothing: same uniform answer, and the
        // bell must not ring a second time.
        REQUIRE(fetch(port, introduce(body)).result_int() == 200);
        notes = ether::test::run(pool.query("SELECT title FROM notifications WHERE kind = "
                                            "'friend'"));
        REQUIRE(notes.rows.size() == 1);

        // Asking for somebody absent answers the SAME body — found and not-found
        // indistinguishable — and leaves nothing behind: no shadow, no pin, no bell.
        const std::string nobody_body =
            R"({"requester":"mallory@d.ca","target":"nobody","public_key":")" + b.public_key_b64() +
            R"("})";
        const auto probe_res = fetch(port, introduce(nobody_body));
        REQUIRE(probe_res.result_int() == 200);
        const auto probe_answer = boost::json::parse(probe_res.body()).as_object();
        CHECK(probe_answer.at("queued").as_bool() == true);
        CHECK(probe_answer.at("domain").as_string() == "a.ca");
        CHECK(probe_answer.at("public_key").as_string() == pinned.public_key_b64());
        CHECK(probe_answer.if_contains("found") == nullptr);
        CHECK(probe_answer.if_contains("target") == nullptr);
        auto shadows = ether::test::run(pool.query(
            "SELECT count(*) FROM users WHERE username = 'mallory' AND domain = 'd.ca'"));
        CHECK(std::stoi(*shadows.rows[0].cells[0]) == 0);
        auto probe_pin = ether::test::run(
            pool.query("SELECT count(*) FROM federation_peers WHERE domain = 'd.ca'"));
        CHECK(std::stoi(*probe_pin.rows[0].cells[0]) == 0);
        rows = ether::test::run(pool.query("SELECT count(*) FROM friendships"));
        CHECK(std::stoi(*rows.rows[0].cells[0]) == 1);
        notes = ether::test::run(
            pool.query("SELECT count(*) FROM notifications WHERE kind = 'friend'"));
        CHECK(std::stoi(*notes.rows[0].cells[0]) == 1);
    }

    guard.reset();
    io.stop();
}

TEST_CASE("federation applier mirrors conversations and resolves shadows", "[fed]") {
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.migrate(ether::db::embedded_migrations()));
    ether::test::run(pool.exec("TRUNCATE users, conversations, conversation_members, "
                               "messages, chat_identities, conversation_keys, notifications, "
                               "federation_outbox, federation_state CASCADE"));

    // The receiver is b.ca; events come from a.ca. bob is b.ca-local and
    // must exist; alice@a.ca will resolve to a freshly created shadow.
    ether::test::run(
        pool.query("INSERT INTO users (username, domain, pass_hash) VALUES ('bob', '', 'x')"));
    ether::test::run(pool.query(
        "INSERT INTO chat_identities (user_id, public_key) "
        "SELECT id, 'bob-ecdh-public' FROM users WHERE username = 'bob' AND domain = ''"));
    const auto events = boost::json::parse(R"([
      {"kind": "conversation",
       "payload": {"origin_uuid": "11111111-1111-4111-8111-111111111111",
                   "kind": "dm", "title": "",
                   "created_by": "alice@a.ca",
                   "members": [{"principal": "alice@a.ca"},
                               {"principal": "bob@b.ca",
                                "wrapped": {"blob": "bag-blob", "iv": "bag-iv",
                                            "generation": 3}}]}},
      {"kind": "message",
       "payload": {"origin_uuid": "11111111-1111-4111-8111-111111111111",
                   "uuid": "22222222-2222-4222-8222-222222222222",
                   "sender": "alice@a.ca", "body": "ciphertext", "iv": "iv",
                   "key_generation": 3,
                   "created_at": "2026-12-11 10:00:00+00",
                   "title": "alice sent you a message", "preview": ""}}
    ])");
    ether::test::run(ether::fed::apply_events(pool, "b.ca", "a.ca", events));

    // Shadow principal created for the remote user.
    auto shadow = ether::test::run(
        pool.query("SELECT id::text FROM users WHERE username = 'alice' AND domain = 'a.ca'"));
    REQUIRE(shadow.rows.size() == 1);

    // Mirror conversation tagged with the emitter's domain; bob is local.
    auto convo = ether::test::run(
        pool.query("SELECT c.id::text, c.origin_uuid::text, m.user_id::text "
                   "FROM conversations c JOIN conversation_members m ON m.conversation_id = c.id "
                   "WHERE c.origin_domain = 'a.ca'"));
    REQUIRE(convo.rows.size() == 2); // alice shadow + local bob
    // The mirror's local id IS the origin uuid: the SPA salts key wraps and message AAD with
    // the conversation id — a diverging mirror id locks every member here out.
    CHECK(*convo.rows[0].cells[0] == "11111111-1111-4111-8111-111111111111");
    CHECK(*convo.rows[0].cells[1] == "11111111-1111-4111-8111-111111111111");

    // The wrapped key bag landed for bob under its era; the message row
    // replicated with the same era tag.
    auto bag = ether::test::run(
        pool.query("SELECT blob, generation FROM conversation_keys WHERE conversation_id = "
                   "(SELECT id FROM conversations WHERE origin_domain = 'a.ca') LIMIT 1"));
    CHECK(bag.rows.size() == 1);
    CHECK(*bag.rows[0].cells[0] == "bag-blob");
    CHECK(std::stoi(*bag.rows[0].cells[1]) == 3);
    auto message =
        ether::test::run(pool.query("SELECT body, key_generation FROM messages WHERE id = "
                                    "'22222222-2222-4222-8222-222222222222'"));
    REQUIRE(message.rows.size() == 1);
    CHECK(*message.rows[0].cells[0] == "ciphertext");
    CHECK(std::stoi(*message.rows[0].cells[1]) == 3);

    // Applying the batch again is a no-op (uuid dedup) — including the
    // unread notifications the message path fans out.
    ether::test::run(ether::fed::apply_events(pool, "b.ca", "a.ca", events));
    auto count = ether::test::run(pool.query("SELECT count(*) FROM messages"));
    CHECK(std::stoi(*count.rows[0].cells[0]) == 1);
    auto notes = ether::test::run(pool.query("SELECT count(*) FROM notifications"));
    CHECK(std::stoi(*notes.rows[0].cells[0]) == 1);

    // A replace membership event is the home's hard cut: eras below the carried one purge here
    // too, or the mirror keeps decrypting messages the home already sealed away.
    ether::test::run(
        pool.query("INSERT INTO conversation_keys (conversation_id, user_id, wrapped_by, blob, iv, "
                   "generation) "
                   "SELECT c.id, m.user_id, m.user_id, 'old-era', 'old-iv', 1 "
                   "FROM conversations c JOIN conversation_members m ON m.conversation_id = c.id "
                   "WHERE c.origin_domain = 'a.ca' AND m.user_id = "
                   "(SELECT id FROM users WHERE username = 'bob' AND domain = '')"));
    const auto cut = boost::json::parse(R"([
      {"kind": "membership",
       "payload": {"origin_uuid": "11111111-1111-4111-8111-111111111111",
                   "principal": "bob@b.ca", "action": "add", "mode": "replace",
                   "wrapped": {"blob": "bag-blob-2", "iv": "bag-iv", "generation": 3,
                               "wrapped_by": "alice@a.ca"}}}
    ])");
    ether::test::run(ether::fed::apply_events(pool, "b.ca", "a.ca", cut));
    auto eras = ether::test::run(pool.query(
        "SELECT generation FROM conversation_keys WHERE conversation_id = "
        "(SELECT id FROM conversations WHERE origin_domain = 'a.ca') ORDER BY generation"));
    REQUIRE(eras.rows.size() == 1);
    CHECK(std::stoi(*eras.rows[0].cells[0]) == 3);

    // A fed call-signal reaches its named LOCAL member's personal channel as
    // one data frame — the mirror resolves the conversation, the sender's
    // shadow, and the to-principals, then blind-relays.
    ether::http::ws_hub hub;
    ether::sync::notifier journal{pool.dsn(), hub};
    journal.start();
    struct stop_journal {
        ether::sync::notifier& notifier;
        ~stop_journal() { notifier.stop(); }
    } stopper{journal};
    const auto bob_row = ether::test::run(
        pool.query("SELECT id::text FROM users WHERE username = 'bob' AND domain = ''"));
    REQUIRE(bob_row.rows.size() == 1);
    const std::string bob_user_id{*bob_row.rows[0].cells[0]};
    net::io_context io;
    // A call-capable socket (tray, phone) also subscribes to its user's call
    // channel — rings ride it, so web sessions are never woken by them.
    auto chan = hub.subscribe(net::make_strand(io),
                              {"user:" + bob_user_id, "user:" + bob_user_id + ":calls"}, true);
    std::this_thread::sleep_for(std::chrono::milliseconds{100});

    const auto signal = boost::json::parse(R"([
      {"kind": "call-signal",
       "payload": {"origin_uuid": "11111111-1111-4111-8111-111111111111",
                   "sender": "alice@a.ca", "blob": "c2Fk", "iv": "aXY=",
                   "to": ["bob@b.ca"]}}
    ])");
    ether::test::run(ether::fed::apply_events(pool, "b.ca", "a.ca", signal));

    std::string frame;
    for (int i = 0; i < 40 && frame.empty(); i += 1) {
        chan->try_receive([&](boost::system::error_code ec, std::string message) {
            if (!ec) {
                frame = message;
            }
        });
        std::this_thread::sleep_for(std::chrono::milliseconds{50});
    }
    REQUIRE(!frame.empty());
    const auto delivered = boost::json::parse(frame).as_object().at("call").as_object();
    CHECK(delivered.at("cid").as_string() == "11111111-1111-4111-8111-111111111111");
    CHECK(delivered.at("blob").as_string() == "c2Fk");
    // The envelope's sender is the local shadow id the mirror's members know.
    const auto alice_shadow = ether::test::run(
        pool.query("SELECT id::text FROM users WHERE username = 'alice' AND domain = 'a.ca'"));
    CHECK(delivered.at("from").as_string() == *alice_shadow.rows[0].cells[0]);

    // A signal naming no local member delivers nothing (the channel stays
    // empty apart from the one frame above).
    const auto stray = boost::json::parse(R"([
      {"kind": "call-signal",
       "payload": {"origin_uuid": "11111111-1111-4111-8111-111111111111",
                   "sender": "alice@a.ca", "blob": "cg==", "iv": "aXY=",
                   "to": ["nobody@b.ca"]}}
    ])");
    ether::test::run(ether::fed::apply_events(pool, "b.ca", "a.ca", stray));
    std::string extra;
    for (int i = 0; i < 10 && extra.empty(); i += 1) {
        chan->try_receive([&](boost::system::error_code ec, std::string message) {
            if (!ec) {
                extra = message;
            }
        });
        std::this_thread::sleep_for(std::chrono::milliseconds{20});
    }
    CHECK(extra.empty());
    // The notifier may still be inside publish when `chan` dies at scope end
    // (production unsubscribes via run_ws before the socket channel dies) —
    // stop the pump and drop the subscription explicitly first.
    journal.stop();
    hub.unsubscribe(chan);
}

TEST_CASE("federation applier guards home conversations and skips poison events", "[fed]") {
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.migrate(ether::db::embedded_migrations()));
    ether::test::run(pool.exec("TRUNCATE users, conversations, conversation_members, "
                               "messages, chat_identities, conversation_keys, notifications, "
                               "federation_outbox, federation_state CASCADE"));
    ether::test::run(
        pool.query("INSERT INTO users (username, domain, pass_hash) VALUES ('carol', '', 'x')"));
    // A HOME conversation: origin_domain = '' — ours, governed here.
    const std::string home_id = "33333333-3333-4333-8333-333333333333";
    ether::test::run(pool.query(
        "INSERT INTO conversations (id, kind, title) VALUES ($1::uuid, 'dm', '')", {home_id}));
    ether::test::run(pool.query("INSERT INTO conversation_members (conversation_id, user_id) "
                                "SELECT $1::uuid, id FROM users WHERE username = 'carol'",
                                {home_id}));
    // The friend's own citizen is a member too — senders must belong to the
    // conversation, so the legit message below needs the shadow in the room.
    ether::test::run(pool.query(
        "INSERT INTO users (username, domain, pass_hash) VALUES ('rita', 'a.ca', '!fed-shadow')"));
    ether::test::run(
        pool.query("INSERT INTO conversation_members (conversation_id, user_id) "
                   "SELECT $1::uuid, id FROM users WHERE username = 'rita' AND domain = 'a.ca'",
                   {home_id}));

    const auto events = boost::json::parse(R"([
      {"kind": "membership",
       "payload": {"origin_uuid": "33333333-3333-4333-8333-333333333333",
                   "principal": "carol", "action": "remove"}},
      {"kind": "message",
       "payload": {"origin_uuid": "33333333-3333-4333-8333-333333333333",
                   "uuid": "44444444-4444-4444-8444-444444444444",
                   "sender": "carol", "body": "spoofed", "iv": "iv",
                   "created_at": "2026-12-11 10:00:00+00",
                   "title": "pretend", "preview": ""}},
      {"kind": "message",
       "payload": {"origin_uuid": "33333333-3333-4333-8333-333333333333",
                   "uuid": "55555555-5555-4555-8555-555555555555",
                   "sender": "rita@a.ca", "body": "legit", "iv": "iv",
                   "created_at": "2026-12-11 10:01:00+00",
                   "title": "from friend", "preview": ""}},
      {"kind": "notification",
       "payload": {"uuid": "66666666-6666-4666-8666-666666666666",
                   "kind": "x", "title": "t", "body": "b", "link": "",
                   "created_at": "2026-12-11 10:02:00+00", "for": "carol"}},
      {"kind": "poison", "payload": {"garbage": 1}}
    ])");
    ether::test::run(ether::fed::apply_events(pool, "b.ca", "a.ca", events));

    // Home membership untouched: the friend cannot remove our local member
    // (carol and rita remain; the bare-name remove named neither).
    auto members = ether::test::run(pool.query(
        "SELECT count(*) FROM conversation_members WHERE conversation_id = $1::uuid", {home_id}));
    CHECK(std::stoi(*members.rows[0].cells[0]) == 2);
    // A message attributed to our LOCAL user by bare name is ignored...
    auto spoofed = ether::test::run(pool.query(
        "SELECT count(*) FROM messages WHERE id = '44444444-4444-4444-8444-444444444444'"));
    CHECK(std::stoi(*spoofed.rows[0].cells[0]) == 0);
    // ...while the friend's own user (rita@a.ca, shadow) gets through.
    auto legit = ether::test::run(pool.query(
        "SELECT count(*) FROM messages WHERE id = '55555555-5555-4555-8555-555555555555'"));
    CHECK(std::stoi(*legit.rows[0].cells[0]) == 1);
    // A notification addressed to a LOCAL user by bare name is refused;
    // the only notification present is the legit message's fan-out.
    auto notes = ether::test::run(pool.query("SELECT title FROM notifications"));
    REQUIRE(notes.rows.size() == 1);
    CHECK(*notes.rows[0].cells[0] == "from friend");
    // The poison event did not halt the batch: everything above was applied.

    // A read notice may only retire bells of the emitter's own citizens:
    // this bell belongs to our LOCAL carol, so it must survive.
    const auto note_id =
        *ether::test::run(pool.query("SELECT id::text FROM notifications")).rows[0].cells[0];
    const auto read = boost::json::parse(R"([{"kind": "notification-read","payload":{"uuid":")" +
                                         note_id + R"("}}])");
    ether::test::run(ether::fed::apply_events(pool, "b.ca", "a.ca", read));
    auto unread =
        ether::test::run(pool.query("SELECT count(*) FROM notifications WHERE read_at IS NULL"));
    CHECK(std::stoi(*unread.rows[0].cells[0]) == 1);

    // A citizen leaving on the mirror side IS the one remove the home
    // accepts: the emitter speaks for its own user only. A third-server
    // member rides along so the fan-out below has a mirror to reach.
    ether::test::run(
        pool.query("INSERT INTO conversation_members (conversation_id, user_id) "
                   "SELECT $1::uuid, id FROM users WHERE username = 'rita' AND domain = 'a.ca' "
                   "ON CONFLICT DO NOTHING",
                   {home_id}));
    ether::test::run(pool.query("INSERT INTO conversation_keys (conversation_id, user_id, "
                                "wrapped_by, blob, iv, generation) "
                                "SELECT $1::uuid, id, id, 'rita-era', 'iv', 2 FROM users "
                                "WHERE username = 'rita' AND domain = 'a.ca' "
                                "ON CONFLICT DO NOTHING",
                                {home_id}));
    ether::test::run(pool.query(
        "INSERT INTO users (username, domain, pass_hash) VALUES ('sara', 'c.ca', '!fed-shadow')"));
    ether::test::run(
        pool.query("INSERT INTO conversation_members (conversation_id, user_id) "
                   "SELECT $1::uuid, id FROM users WHERE username = 'sara' AND domain = 'c.ca'",
                   {home_id}));
    const auto leaving = boost::json::parse(R"([
      {"kind": "membership",
       "payload": {"origin_uuid": "33333333-3333-4333-8333-333333333333",
                   "principal": "rita@a.ca", "action": "remove"}}
    ])");
    ether::test::run(ether::fed::apply_events(pool, "b.ca", "a.ca", leaving));
    auto rita_members = ether::test::run(pool.query(
        "SELECT count(*) FROM conversation_members WHERE conversation_id = $1::uuid AND user_id = "
        "(SELECT id FROM users WHERE username = 'rita' AND domain = 'a.ca')",
        {home_id}));
    CHECK(std::stoi(*rita_members.rows[0].cells[0]) == 0);
    auto rita_bags = ether::test::run(pool.query(
        "SELECT count(*) FROM conversation_keys WHERE conversation_id = $1::uuid", {home_id}));
    CHECK(std::stoi(*rita_bags.rows[0].cells[0]) == 0);
    auto stale = ether::test::run(pool.query(
        "SELECT keys_stale::int::text FROM conversations WHERE id = $1::uuid", {home_id}));
    CHECK(*stale.rows[0].cells[0] == "1");
    // Carol herself stayed (her remove event above was refused).
    members = ether::test::run(pool.query(
        "SELECT count(*) FROM conversation_members WHERE conversation_id = $1::uuid", {home_id}));
    CHECK(std::stoi(*members.rows[0].cells[0]) == 2); // carol + sara

    // A removal the home applies is fanned out to the remaining mirrors, so a third
    // server does not keep a departed member (and wrap for them) until its next
    // rotation. Only a genuine departure fans out — replays of a spent remove stay
    // quiet.
    auto fanout = ether::test::run(
        pool.query("SELECT domain, payload::text FROM federation_outbox WHERE domain <> 'a.ca'"));
    REQUIRE(fanout.rows.size() == 1);
    CHECK(*fanout.rows[0].cells[0] == "c.ca");
    CHECK(fanout.rows[0].cells[1]->find("\"action\": \"remove\"") != std::string::npos);
    ether::test::run(ether::fed::apply_events(pool, "b.ca", "a.ca", leaving));
    fanout = ether::test::run(pool.query("SELECT count(*) FROM federation_outbox"));
    CHECK(std::stoi(*fanout.rows[0].cells[0]) == 1); // the replay added nothing new
}

TEST_CASE("federation applier applies friend events and keeps the social graph", "[fed]") {
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.migrate(ether::db::embedded_migrations()));
    ether::test::run(pool.exec("TRUNCATE users, friendships, notifications, user_blocks CASCADE"));

    // bob is b.ca-local; alice@a.ca resolves to a fresh shadow.
    ether::test::run(
        pool.query("INSERT INTO users (username, domain, pass_hash) VALUES ('bob', '', 'x')"));

    const auto request_events = boost::json::parse(R"([
      {"kind": "friend-request",
       "payload": {"requester": "alice@a.ca", "addressee": "bob@b.ca", "state": "pending"}}
    ])");
    ether::test::run(ether::fed::apply_events(pool, "b.ca", "a.ca", request_events));

    // Pending row in the receiver's orientation (shadow requester, local
    // addressee) plus the notification that pulled bob's attention.
    auto row = ether::test::run(
        pool.query("SELECT state, (SELECT count(*) FROM users s WHERE s.id = f.requester "
                   "AND s.domain = 'a.ca'), addressee = "
                   "(SELECT id FROM users WHERE username = 'bob' AND domain = '') "
                   "FROM friendships f"));
    REQUIRE(row.rows.size() == 1);
    CHECK(*row.rows[0].cells[0] == "pending");
    CHECK(std::stoi(*row.rows[0].cells[1]) == 1);
    CHECK(*row.rows[0].cells[2] == "t");
    auto notes =
        ether::test::run(pool.query("SELECT title, subject_id = (SELECT id::text FROM friendships) "
                                    "FROM notifications WHERE kind = 'friend'"));
    REQUIRE(notes.rows.size() == 1);
    CHECK(*notes.rows[0].cells[0] == "alice sent you a friend request");
    // The bell carries the friendship row id: accept/deny retire it by that
    // subject, which an empty subject never could.
    CHECK(*notes.rows[0].cells[1] == "t");

    // Acceptance flips the row; the acceptance notification goes to the
    // requester on THEIR side, not here.
    const auto accepted = boost::json::parse(R"([
      {"kind": "friend-response",
       "payload": {"requester": "alice@a.ca", "addressee": "bob@b.ca", "state": "accepted"}}
    ])");
    ether::test::run(ether::fed::apply_events(pool, "b.ca", "a.ca", accepted));
    row = ether::test::run(pool.query("SELECT state FROM friendships"));
    REQUIRE(row.rows.size() == 1);
    CHECK(*row.rows[0].cells[0] == "accepted");
    notes = ether::test::run(pool.query("SELECT count(*) FROM notifications"));
    CHECK(std::stoi(*notes.rows[0].cells[0]) == 1);

    // Removal deletes the pair — either orientation.
    const auto removed = boost::json::parse(R"([
      {"kind": "friend-remove",
       "payload": {"requester": "alice@a.ca", "addressee": "bob@b.ca"}}
    ])");
    ether::test::run(ether::fed::apply_events(pool, "b.ca", "a.ca", removed));
    auto count = ether::test::run(pool.query("SELECT count(*) FROM friendships"));
    CHECK(std::stoi(*count.rows[0].cells[0]) == 0);

    // States are pinned to their event kind: a request may only ask (an accepted one would
    // pair the two users with no consent step here) and only a response answers.
    const auto forged = boost::json::parse(R"([
      {"kind": "friend-request",
       "payload": {"requester": "alice@a.ca", "addressee": "bob@b.ca", "state": "accepted"}},
      {"kind": "friend-response",
       "payload": {"requester": "alice@a.ca", "addressee": "bob@b.ca", "state": "pending"}}
    ])");
    ether::test::run(ether::fed::apply_events(pool, "b.ca", "a.ca", forged));
    count = ether::test::run(pool.query("SELECT count(*) FROM friendships"));
    CHECK(std::stoi(*count.rows[0].cells[0]) == 0);

    // A denied response retires the addressee's bell with the ask. The stale
    // bell from the accepted flow above is cleared so the count isolates it.
    ether::test::run(pool.exec("DELETE FROM notifications"));
    ether::test::run(ether::fed::apply_events(pool, "b.ca", "a.ca", request_events));
    const auto denied = boost::json::parse(R"([
      {"kind": "friend-response",
       "payload": {"requester": "alice@a.ca", "addressee": "bob@b.ca", "state": "denied"}}
    ])");
    ether::test::run(ether::fed::apply_events(pool, "b.ca", "a.ca", denied));
    auto state = ether::test::run(pool.query("SELECT state, count(*) FROM friendships "
                                             "GROUP BY state"));
    REQUIRE(state.rows.size() == 1);
    CHECK(*state.rows[0].cells[0] == "denied");
    notes = ether::test::run(pool.query("SELECT count(*) FROM notifications"));
    CHECK(std::stoi(*notes.rows[0].cells[0]) == 0);

    // A block always outranks the graph: a re-request after a block is
    // skipped, so the denied row cannot come back to pending either.
    ether::test::run(pool.query("INSERT INTO user_blocks (blocker, blocked) "
                                "SELECT u1.id, u2.id FROM users u1, users u2 "
                                "WHERE (u1.username, u1.domain) = ('bob', '') "
                                "AND (u2.username, u2.domain) = ('alice', 'a.ca')"));
    ether::test::run(ether::fed::apply_events(pool, "b.ca", "a.ca", request_events));
    state = ether::test::run(pool.query("SELECT state FROM friendships"));
    REQUIRE(state.rows.size() == 1);
    CHECK(*state.rows[0].cells[0] == "denied");
}

TEST_CASE("federation keep-list preserves friend and group domains", "[fed]") {
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.migrate(ether::db::embedded_migrations()));
    ether::test::run(pool.exec("TRUNCATE users, friendships, groups, group_members, "
                               "conversations, conversation_members, notifications CASCADE"));

    // A friend shadow on gone.ca, plus a group membership to a second shadow
    // on the same domain — neither has any chat footprint.
    ether::test::run(pool.query("INSERT INTO users (username, domain, pass_hash) VALUES "
                                "('local', '', 'x'), ('oldfriend', 'gone.ca', '!shadow'), "
                                "('groupmate', 'gone.ca', '!shadow')"));
    ether::test::run(
        pool.query("INSERT INTO friendships (requester, addressee, state) "
                   "SELECT (SELECT id FROM users WHERE username = 'local' AND domain = ''), "
                   "(SELECT id FROM users WHERE username = 'oldfriend'), 'accepted'"));
    ether::test::run(
        pool.query("INSERT INTO groups (name, owner_id) SELECT 'g', (SELECT id FROM users WHERE "
                   "username = 'local')"));
    ether::test::run(pool.query("INSERT INTO group_members (group_id, user_id) "
                                "SELECT g.id, u.id FROM groups g, users u WHERE g.name = 'g' "
                                "AND u.username = 'groupmate'"));

    const auto kept = ether::test::run(ether::sync::federation_keep_domains(pool));
    CHECK(std::find(kept.begin(), kept.end(), "gone.ca") != kept.end());

    // Pruning with the computed keep-list preserves both shadows: the social
    // graph outlives the revoke, so a later re-pair reconnects them.
    const auto pruned = ether::test::run(ether::sync::prune_federation_shadows(pool, kept));
    CHECK(pruned == 0);
    auto alive =
        ether::test::run(pool.query("SELECT count(*) FROM users WHERE domain = 'gone.ca'"));
    CHECK(std::stoi(*alive.rows[0].cells[0]) == 2);
}

TEST_CASE("federation applier maintains remote space access", "[fed]") {
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.migrate(ether::db::embedded_migrations()));
    ether::test::run(pool.exec("TRUNCATE users, federation_peers, federation_space_access, "
                               "notifications CASCADE"));

    ether::test::run(
        pool.query("INSERT INTO users (username, domain, pass_hash) VALUES ('bob', '', 'x')"));
    // Space events ride admin-paired channels only — the emitter must hold a
    // paired peers row or the applier refuses them.
    ether::test::run(pool.query("INSERT INTO federation_peers (domain, public_key, pair, mode) "
                                "VALUES ('a.ca', 'peer-key', 'client', 'paired')"));

    const auto granted = boost::json::parse(R"([
      {"kind": "grant",
       "payload": {"space_id": "11111111-1111-4111-8111-111111111111",
                   "space_name": "photos", "space_kind": "gallery",
                   "owner_username": "alice", "principal": "bob@b.ca", "role": "editor"}}
    ])");
    ether::test::run(ether::fed::apply_events(pool, "b.ca", "a.ca", granted));

    auto row = ether::test::run(pool.query(
        "SELECT space_name, space_kind, owner_username, role FROM federation_space_access"));
    REQUIRE(row.rows.size() == 1);
    CHECK(*row.rows[0].cells[0] == "photos");
    CHECK(*row.rows[0].cells[1] == "gallery");
    CHECK(*row.rows[0].cells[2] == "alice");
    CHECK(*row.rows[0].cells[3] == "editor");
    auto notes =
        ether::test::run(pool.query("SELECT title FROM notifications WHERE kind = 'space'"));
    REQUIRE(notes.rows.size() == 1);
    CHECK(*notes.rows[0].cells[0] == "alice shared photos with you");

    // Rename meta updates the row; deletion clears it.
    const auto meta = boost::json::parse(R"([
      {"kind": "space-meta",
       "payload": {"space_id": "11111111-1111-4111-8111-111111111111",
                   "space_name": "photos-old", "owner_username": "alice",
                   "principal": "bob@b.ca"}}
    ])");
    ether::test::run(ether::fed::apply_events(pool, "b.ca", "a.ca", meta));
    row = ether::test::run(pool.query("SELECT space_name FROM federation_space_access"));
    REQUIRE(row.rows.size() == 1);
    CHECK(*row.rows[0].cells[0] == "photos-old");

    const auto deleted = boost::json::parse(R"([
      {"kind": "space-deleted",
       "payload": {"space_id": "11111111-1111-4111-8111-111111111111",
                   "principal": "bob@b.ca"}}
    ])");
    ether::test::run(ether::fed::apply_events(pool, "b.ca", "a.ca", deleted));
    row = ether::test::run(pool.query("SELECT count(*) FROM federation_space_access"));
    CHECK(std::stoi(*row.rows[0].cells[0]) == 0);

    // Re-grant restores; a revoke for another principal leaves ours alone.
    ether::test::run(ether::fed::apply_events(pool, "b.ca", "a.ca", granted));
    const auto other_revoked = boost::json::parse(R"([
      {"kind": "grant-revoked",
       "payload": {"space_id": "11111111-1111-4111-8111-111111111111",
                   "principal": "trudy@b.ca"}}
    ])");
    ether::test::run(ether::fed::apply_events(pool, "b.ca", "a.ca", other_revoked));
    row = ether::test::run(pool.query("SELECT count(*) FROM federation_space_access"));
    CHECK(std::stoi(*row.rows[0].cells[0]) == 1);
    const auto revoked = boost::json::parse(R"([
      {"kind": "grant-revoked",
       "payload": {"space_id": "11111111-1111-4111-8111-111111111111",
                   "principal": "bob@b.ca"}}
    ])");
    ether::test::run(ether::fed::apply_events(pool, "b.ca", "a.ca", revoked));
    row = ether::test::run(pool.query("SELECT count(*) FROM federation_space_access"));
    CHECK(std::stoi(*row.rows[0].cells[0]) == 0);

    // A TOFU social pin carries chat and friendships, never spaces: with the
    // pairing demoted to social, the same grant event is refused.
    ether::test::run(pool.query("UPDATE federation_peers SET mode = 'social' "
                                "WHERE domain = 'a.ca'"));
    ether::test::run(ether::fed::apply_events(pool, "b.ca", "a.ca", granted));
    row = ether::test::run(pool.query("SELECT count(*) FROM federation_space_access"));
    CHECK(std::stoi(*row.rows[0].cells[0]) == 0);
}

TEST_CASE("federation keep-list preserves space-access domains", "[fed]") {
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.migrate(ether::db::embedded_migrations()));
    ether::test::run(pool.exec("TRUNCATE users, federation_space_access CASCADE"));

    ether::test::run(pool.query("INSERT INTO users (username, domain, pass_hash) VALUES "
                                "('bob', '', 'x'), ('remotesally', 'gone.ca', '!fed-shadow')"));
    ether::test::run(
        pool.query("INSERT INTO federation_space_access (user_id, origin_domain, origin_space_id) "
                   "VALUES ((SELECT id FROM users WHERE username = 'bob'), 'gone.ca', "
                   "'11111111-1111-4111-8111-111111111111')"));

    const auto kept = ether::test::run(ether::sync::federation_keep_domains(pool));
    CHECK(std::find(kept.begin(), kept.end(), "gone.ca") != kept.end());
    const auto pruned = ether::test::run(ether::sync::prune_federation_shadows(pool, kept));
    CHECK(pruned == 0);
}

// Messages, receipts and call signals are always emitted by the actor's own server,
// so the citizenship check must hold on MIRRORS too or bare senders resolve locally.
TEST_CASE("federation applier rejects mirror-side forgeries and blocked pairs", "[fed]") {
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.migrate(ether::db::embedded_migrations()));
    ether::test::run(pool.exec("TRUNCATE users, conversations, conversation_members, "
                               "messages, chat_identities, conversation_keys, notifications, "
                               "user_blocks, federation_outbox, federation_state CASCADE"));

    // The receiver is b.ca; events come from a.ca. Local bob mirrors the
    // emitter's conversation; local eve exists but is NOT a member.
    ether::test::run(pool.query("INSERT INTO users (username, domain, pass_hash) VALUES "
                                "('bob', '', 'x'), ('eve', '', 'x')"));
    ether::test::run(pool.query("INSERT INTO users (username, domain, pass_hash) VALUES "
                                "('alice', 'a.ca', '!fed-shadow')"));
    ether::test::run(
        pool.query("INSERT INTO conversations (id, kind, title, origin_domain, origin_uuid) "
                   "VALUES ('11111111-1111-4111-8111-111111111111', 'dm', '', 'a.ca', "
                   "'11111111-1111-4111-8111-111111111111')"));
    ether::test::run(
        pool.query("INSERT INTO conversation_members (conversation_id, user_id) "
                   "SELECT '11111111-1111-4111-8111-111111111111'::uuid, id FROM users "
                   "WHERE (username, domain) IN (('bob', ''), ('alice', 'a.ca'))"));

    // A bare-name sender on a mirror resolves to our LOCAL bob: the citizen
    // check must refuse it before any principal resolution.
    const auto forged = boost::json::parse(R"([
      {"kind": "message",
       "payload": {"origin_uuid": "11111111-1111-4111-8111-111111111111",
                   "uuid": "22222222-2222-4222-8222-222222222222",
                   "sender": "bob", "body": "spoofed-as-local", "iv": "iv",
                   "created_at": "2026-12-11 10:00:00+00",
                   "title": "pretend", "preview": ""}}
    ])");
    ether::test::run(ether::fed::apply_events(pool, "b.ca", "a.ca", forged));
    auto spoofed = ether::test::run(pool.query(
        "SELECT count(*) FROM messages WHERE id = '22222222-2222-4222-8222-222222222222'"));
    CHECK(std::stoi(*spoofed.rows[0].cells[0]) == 0);

    // A bare-name membership add must not pull our local user into the mirror
    // either — bare principals are forgeries on every locus.
    const auto bare_join = boost::json::parse(R"([
      {"kind": "membership",
       "payload": {"origin_uuid": "11111111-1111-4111-8111-111111111111",
                   "principal": "eve", "action": "add"}}
    ])");
    ether::test::run(ether::fed::apply_events(pool, "b.ca", "a.ca", bare_join));
    auto eve_member = ether::test::run(
        pool.query("SELECT count(*) FROM conversation_members WHERE user_id = "
                   "(SELECT id FROM users WHERE username = 'eve' AND domain = '')"));
    CHECK(std::stoi(*eve_member.rows[0].cells[0]) == 0);

    // The friend's own citizen still gets through on the mirror.
    const auto legit = boost::json::parse(R"([
      {"kind": "message",
       "payload": {"origin_uuid": "11111111-1111-4111-8111-111111111111",
                   "uuid": "33333333-3333-4333-8333-333333333333",
                   "sender": "alice@a.ca", "body": "ciphertext", "iv": "iv",
                   "created_at": "2026-12-11 10:01:00+00",
                   "title": "from friend", "preview": ""}}
    ])");
    ether::test::run(ether::fed::apply_events(pool, "b.ca", "a.ca", legit));
    auto stored = ether::test::run(pool.query(
        "SELECT count(*) FROM messages WHERE id = '33333333-3333-4333-8333-333333333333'"));
    CHECK(std::stoi(*stored.rows[0].cells[0]) == 1);
    // The mirror fanned out bob's unread bell exactly once.
    auto notes = ether::test::run(pool.query("SELECT count(*) FROM notifications"));
    CHECK(std::stoi(*notes.rows[0].cells[0]) == 1);

    // A block between the sender and any member drops the message on ingest —
    // the mirror must not store it or ring bells for a blocked sender.
    ether::test::run(pool.query("INSERT INTO user_blocks (blocker, blocked) "
                                "SELECT blocker.id, blocked.id FROM users blocker, users blocked "
                                "WHERE (blocker.username, blocker.domain) = ('bob', '') "
                                "AND (blocked.username, blocked.domain) = ('alice', 'a.ca')"));
    const auto blocked_msg = boost::json::parse(R"([
      {"kind": "message",
       "payload": {"origin_uuid": "11111111-1111-4111-8111-111111111111",
                   "uuid": "44444444-4444-4444-8444-444444444444",
                   "sender": "alice@a.ca", "body": "blocked", "iv": "iv",
                   "created_at": "2026-12-11 10:02:00+00",
                   "title": "should drop", "preview": ""}}
    ])");
    ether::test::run(ether::fed::apply_events(pool, "b.ca", "a.ca", blocked_msg));
    auto dropped = ether::test::run(pool.query(
        "SELECT count(*) FROM messages WHERE id = '44444444-4444-4444-8444-444444444444'"));
    CHECK(std::stoi(*dropped.rows[0].cells[0]) == 0);
    notes = ether::test::run(pool.query("SELECT count(*) FROM notifications"));
    CHECK(std::stoi(*notes.rows[0].cells[0]) == 1);
}
