// Fediverse citizen end-to-end: a real loopback ActivityPub peer (TLS server
// on 127.0.0.1, allowed by the scraper's test-only loopback hook) speaks the
// whole protocol with a full etherd stack — WebFinger resolution, a signed
// Follow out, an Accept back in, an inbound Create landing on the timeline,
// and an outbound compose delivery arriving at the peer's inbox.
#include <boost/asio.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/beast.hpp>
#include <boost/beast/ssl.hpp>
#include <boost/json.hpp>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <chrono>
#include <cstdio>
#include <format>
#include <fstream>
#include <mutex>
#include <thread>
#include <vector>

#include <ether/api/api.hpp>
#include <ether/db/migrations.hpp>
#include <ether/db/pool.hpp>
#include <ether/sync/httpsig.hpp>
#include <ether/sync/repo.hpp>
#include <ether/sync/routes.hpp>
#include <ether/sync/scraper.hpp>

#include "support.hpp"

namespace beast = boost::beast;
namespace http = beast::http;
namespace net = boost::asio;
namespace ssl = net::ssl;
namespace json = boost::json;

using ether::test::run;
using ether::test::send;

namespace {

// Self-signed peer certificate material (CN=127.0.0.1), regenerated at the
// start of the branch and stable since — the transport never verifies it
// (scraper verify_none), the pinning story lives in the tray, not here.
constexpr std::string_view kPeerCertPem = R"PEER(-----BEGIN CERTIFICATE-----
MIIC+TCCAeGgAwIBAgIUQzfBIZc4KNPfBgsoCMVhplJ6UMkwDQYJKoZIhvcNAQEL
BQAwFDESMBAGA1UEAwwJMTI3LjAuMC4xMB4XDTI2MTIyMzIxMTAxNloXDTM2MTIy
MDIxMTAxNlowFDESMBAGA1UEAwwJMTI3LjAuMC4xMIIBIjANBgkqhkiG9w0BAQEF
AAOCAQ8AMIIBCgKCAQEA1OhpmBGymS7NoeCqB+sCThEKkbwMGbklpWp8hfDcj8Fn
fWuv66li5RHM8wGwqeQ6dUwTFvJ5dmWXTrM1+G9IyEBKbxCED5iOTO+dzOThjDnA
VJyzEc4098twCaUWXhGnUcGmzjm7I+6hl1naqckh3MwMwpULF0H5mXj1XrmDcEGM
Kvfhoow238vgAzGR0kL43UB22W2grneOa8YBd3R9rYxfcSV5DiJiiShz3vPAUopr
lVwYUX816oPL/dI43V7th5VEpueaXyRzYfnnxnP243CLCgihtKFY1GMqEVkEgSaB
L8Kq3ygPdKJXWTqt4eKNZrUuME47JtuXHkodDe8LEwIDAQABo0MwQTAdBgNVHQ4E
FgQUqa1EGhzUhnYEO5zuAigOV54G0JswDwYDVR0TAQH/BAUwAwEB/zAPBgNVHREE
CDAGhwR/AAABMA0GCSqGSIb3DQEBCwUAA4IBAQCWn2OHT41mR2asoleDkMAiZNrN
jPUyoSIW9zO7d5T25Dpkce3QCG6THSzcykUDTcuw42FareusqbcaeAmyBlcdrHlD
zQ7JxSNsTX+483Slnjn+lvd2TJhVjvitpDQA3FW+4LwOUWj/z4uWSKvJ28wUXGfT
g2dHg8rIHqEO1+mIyIogaWkwUvSHIbEqNxbiEdGaLUiKZmy8za3OHI/gyGhRa5BQ
eArr2ZznsOhLjFgH3809c0blwwg5TSj65WZANAxZTVAhiNS1R+yUikJCllze0lpj
y4+WpSpGiaSmKYRFz7869Md+ksLhdks2GiLdk/qUWSwnGIGefu4klv0Ywqpq
-----END CERTIFICATE-----)PEER";
constexpr std::string_view kPeerKeyPem = R"PEER(-----BEGIN PRIVATE KEY-----
MIIEvQIBADANBgkqhkiG9w0BAQEFAASCBKcwggSjAgEAAoIBAQDU6GmYEbKZLs2h
4KoH6wJOEQqRvAwZuSWlanyF8NyPwWd9a6/rqWLlEczzAbCp5Dp1TBMW8nl2ZZdO
szX4b0jIQEpvEIQPmI5M753M5OGMOcBUnLMRzjT3y3AJpRZeEadRwabOObsj7qGX
WdqpySHczAzClQsXQfmZePVeuYNwQYwq9+GijDbfy+ADMZHSQvjdQHbZbaCud45r
xgF3dH2tjF9xJXkOImKJKHPe88BSimuVXBhRfzXqg8v90jjdXu2HlUSm55pfJHNh
+efGc/bjcIsKCKG0oVjUYyoRWQSBJoEvwqrfKA90oldZOq3h4o1mtS4wTjsm25ce
Sh0N7wsTAgMBAAECggEABcwC/ZyUJYH8U1YDCyglurgE3UCNGJfNijPccOeRk2oL
eU/ygEYiZssVrqzzGtnkXy4GrwjdfPdf9Hw1eGHMGre1aLfyAI+BmfkRB0BY68p+
wOieiSbGLNQ7MegIZ3mvk2Hkbf6gaJmmVX3Ua4Vwbv4w5fNmhxsvj2aXUVCK+NMJ
vR9to7/ESf4rKsGXKGay24hLc/ktvruL2TKiFLzlRcWDWNDBkny7tdRiDC1MKBsZ
SDSDZp0LSkqNNFMPnBOalIfCXI9DD8Np0KkaCt1ckwRX7Gp4oAph8YC+P8jsJUcK
efTspI4Vs9gPGq6kaLm8upwTKFSkJS8LcIyEbDG5EQKBgQDzEu+UmAfMjDuOra1n
4/bD87u4+rqHv+kULQX2slSc4/33xDPYTuHUl8/7fZApvEy5WFlyPOq/NcURXW2J
h680XFP7RCFG0CttdutKxKDx7oWEPm5FcjRHZqjKldtqgW3vmZXJllQWdC6OlWVC
g8uIJUi+0qlrOahBapJgqbK3DwKBgQDgOtAuvpDOJ9PAlop9Fa9rR/utPzCkOJJa
k3DHxpdazz1UdiAOHngw1sMrOvoQgOKnm2H3aD4cebegyrTON6vmI/nFLfnbL+4u
IqXIVqtUyLa6P3dvWmI5cXlyhCj3goGSEyI8JOok6ZbiI1xZnHKhPS0r4Pjt9vUn
RwjMTNvLvQKBgFtI7Th8r9EdiPBYQRsW/YExc3pQjuSUKdAt6GNxLV2OMb5urJm7
ZgwUx0LHMPC7ioTArTa9sdsFMnEHCS/xCNc9JTzjpSuW2fhOBKcbmOXCkdnMKFVk
QkXeQ91w0en5mXO11g7SqdmU4Dcj29dS74i9l8gyDPX7vThz8Wzjzf35AoGAZctN
Z2sr4etCvlOZW1/U2yc6olPliSgFiQkWUhtd6uPaO9XEh6RdfA6DW8TScVuRifWI
bADu8Y5wRpa/rj6n0zrR0SomG9OOlXM1P9XYwgy8p6DYX7zwipNxRwOodXTRzbbR
++vmQAura84Rxry3bWuQbjMbzywl70bYP6dEwSECgYEAsC8fqzn1uansNg7byfre
iooQ3QKkfCiI3tGb2BudoqjsulyEuDLJasOwkySFK09mCGWZJqr0L4IjbALLE+5S
vAC3GnMZ9J+L4DC7I3rVgJyBI9ow+Tny93hMQs9MjT/xu0QBwM6KXXI3WDFdSfej
Qk2gRuO6DgS3iHxmSaed+ag=
-----END PRIVATE KEY-----)PEER";

// RFC 7231 date in the exact shape the server's freshness check parses.
std::string http_date_now() {
    const auto now = std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now());
    return std::format("{:%a, %d %b %Y %H:%M:%S} GMT", now);
}

// A blocking single-threaded TLS peer: WebFinger, actor document and an inbox
// that captures every delivered activity. Sequential by design — the server's
// deliveries and resolutions are serial.
struct fake_peer {
    std::string private_pem;
    std::string public_pem;
    unsigned port{0};
    std::vector<std::string> received;
    std::string actor_url;
    std::string inbox_url;
    std::mutex mu;

    void start() {
        auto keys = ether::sync::httpsig::generate_actor_keypair();
        private_pem = keys.private_pem;
        public_pem = keys.public_pem;
        std::thread([this] { serve_loop(); }).detach();
    }

    void stop() {
        // Sync accept has no clean cancel: the test process tears the peer
        // down at exit; closing the listener just ends the accept loop.
        if (acceptor_.has_value()) {
            boost::system::error_code ec;
            acceptor_->close(ec);
        }
    }

    // The signed activities the peer's inbox has received, in arrival order.
    std::vector<std::string> snapshot() {
        std::lock_guard lock{mu};
        return received;
    }

  private:
    net::io_context io_;
    std::optional<ssl::context> tls_;
    std::optional<net::ip::tcp::acceptor> acceptor_;
    std::mutex mu_;

    using peer_stream = beast::ssl_stream<beast::tcp_stream>;

    void serve_loop() {
        std::fprintf(stderr, "peer: serving\n");
        const std::string cert_pem{kPeerCertPem};
        const std::string key_pem{kPeerKeyPem};
        // The PEM material lands beside the caller's CWD-independent fixtures:
        // written from the embedded constants so the test never depends on
        // process CWD (ctest runs from the build directory).
        const std::string cert_path = "fediverse-peer-cert.pem"; // CWD (build dir), gitignored
        const std::string key_path = "fediverse-peer-key.pem";
        {
            std::ofstream out{cert_path, std::ios::binary | std::ios::trunc};
            out << cert_pem;
            std::ofstream kout{key_path, std::ios::binary | std::ios::trunc};
            kout << key_pem;
        }
        ssl::context ctx{ssl::context::tls_server};
        boost::system::error_code ec;
        ctx.use_certificate_chain_file(cert_path, ec);
        ctx.use_private_key_file(key_path, ssl::context::file_format::pem, ec);
        if (ec) {
            return; // PEM write/cert load failure: peer never comes up
        }
        tls_.emplace(std::move(ctx));
        acceptor_.emplace(io_);
        acceptor_->open(net::ip::tcp::v4(), ec);
        acceptor_->set_option(net::socket_base::reuse_address(true), ec);
        acceptor_->bind({net::ip::address_v4::loopback(), static_cast<unsigned short>(port)}, ec);
        acceptor_->listen(net::socket_base::max_listen_connections, ec);
        port = acceptor_->local_endpoint().port();
        // Actor/inbox URLs are built only after the real port is known — a
        // URL minted from the pre-bind port would point at port 0.
        actor_url = "https://127.0.0.1:" + std::to_string(port) + "/users/eva";
        inbox_url = "https://127.0.0.1:" + std::to_string(port) + "/inbox/eva";
        std::fprintf(stderr, "peer: listening on %u\n", port);
        for (;;) {
            net::ip::tcp::socket raw{io_};
            net::ip::tcp::endpoint remote;
            if (acceptor_->accept(raw, remote, ec)) {
                return;
            }
            std::fprintf(stderr, "peer: connection accepted\n");
            peer_stream stream{std::move(raw), *tls_};
            try {
                handle_one(stream);
            } catch (const std::exception& err) {
                std::fprintf(stderr, "peer connection error: %s\n", err.what());
            }
        }
    }

    void handle_one(peer_stream& stream) {
        stream.next_layer().expires_after(std::chrono::seconds{10});
        boost::system::error_code hs_ec;
        stream.handshake(ssl::stream_base::server, hs_ec);
        if (hs_ec) {
            std::fprintf(stderr, "peer: handshake failed: %s\n", hs_ec.message().c_str());
            return;
        }
        std::fprintf(stderr, "peer: handshake ok\n");
        beast::flat_buffer buffer;
        http::request<http::string_body> req;
        http::read(stream, buffer, req);

        std::string body;
        std::string type = "application/json";
        if (req.target().find("webfinger") != std::string::npos) {
            body = json::serialize(json::object{
                {"subject", "acct:eva@127.0.0.1:" + std::to_string(port)},
                {"links", json::array{json::object{{"rel", "self"},
                                                   {"type", "application/activity+json"},
                                                   {"href", actor_url}}}}});
            type = "application/jrd+json";
        } else if (req.target().find("/users/eva") != std::string::npos) {
            body = json::serialize(
                json::object{{"@context", "https://www.w3.org/ns/activitystreams"},
                             {"id", actor_url},
                             {"type", "Person"},
                             {"preferredUsername", "eva"},
                             {"inbox", inbox_url},
                             {"publicKey", json::object{{"id", actor_url + "#main-key"},
                                                        {"owner", actor_url},
                                                        {"publicKeyPem", public_pem}}}});
            type = "application/activity+json";
        } else if (req.target().find("/inbox/eva") != std::string::npos) {
            {
                std::lock_guard lock{mu};
                received.push_back(std::string{req.body()});
            }
            http::response<http::string_body> res{http::status::accepted, req.version()};
            res.set(http::field::connection, "close");
            res.prepare_payload();
            beast::error_code ec;
            http::write(stream, res, ec);
            boost::system::error_code se;
            stream.shutdown(se); // ssl shutdown (error expected when peer is gone)
            return;
        }
        http::response<http::string_body> res{http::status::ok, req.version()};
        res.set(http::field::content_type, type);
        res.set(http::field::connection, "close");
        res.body() = body;
        res.prepare_payload();
        http::write(stream, res);
        boost::system::error_code se;
        stream.shutdown(se);
    }
};

} // namespace

TEST_CASE("fediverse citizen loop against a loopback activitypub peer") {
    auto pool = ether::test::make_pool_or_skip();
    run(pool.migrate(ether::db::embedded_migrations()));
    run(pool.exec("TRUNCATE chunks, users, spaces, nodes, versions, journal, "
                  "chunk_refs, shares, grants, groups, group_members, sessions, "
                  "fediverse_actors, fediverse_follows, fediverse_followers, "
                  "fediverse_posts, fediverse_deliveries, fediverse_items, "
                  "fediverse_item_reads, fediverse_media, fediverse_remote_keys, "
                  "fediverse_blocked_domains CASCADE"));
    ether::sync::set_guard_allow_loopback(true);
    fake_peer peer;
    peer.start();
    for (int i = 0; i < 200 && peer.port == 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds{10});
    }
    REQUIRE(peer.port != 0);

    ether::test::temp_dir store{"ether-fedstore-"};
    ether::store::storage_params sp;
    sp.root = store.path;
    ether::store::store storage{sp, pool};
    run(storage.open());
    net::io_context io;
    ether::http::registry metrics;
    ether::http::router routes;
    ether::http::ws_hub hub;
    const ether::sync::fediverse_config cfg{
        .enabled = true, .domain = "test.example", .media_cache_gib = 1};
    etherd::wire_api_routes(routes, pool, {.time_cost = 1, .memory_kib = 8192, .parallelism = 1});
    ether::sync::wire_sync_routes(routes, pool, storage, cfg);
    ether::http::server server{io,      {"127.0.0.1", 0},    routes, metrics, std::nullopt, &hub,
                               nullptr, (8u + 1024u) * 1024u};
    server.start();
    // The stack's io loop lives on its own thread — without it the listener
    // never services a request.
    std::thread io_runner{[&io] { io.run(); }};
    io_runner.detach();
    const std::string port = std::to_string(server.port());
    std::fprintf(stderr, "fediverse-e2e: stack listening on 127.0.0.1:%s\n", port.c_str());

    // alice signs up and self-administers (promoted below).
    REQUIRE(
        send(port, http::verb::post, "/api/v1/auth/register", "",
             json::serialize(json::object{{"username", "alice"}, {"password", "alice pass 123"}}))
            .result_int() == 201);
    const auto login =
        send(port, http::verb::post, "/api/v1/auth/login", "",
             json::serialize(json::object{{"username", "alice"}, {"password", "alice pass 123"}}));
    const std::string alice_token =
        std::string{json::parse(login.body()).as_object().at("token").as_string()};
    run(pool.exec("UPDATE users SET role = 'admin' WHERE username = 'alice'"));
    // Role changed server-side; re-login so the session carries it.
    const auto relogin =
        send(port, http::verb::post, "/api/v1/auth/login", "",
             json::serialize(json::object{{"username", "alice"}, {"password", "alice pass 123"}}));
    const std::string token =
        std::string{json::parse(relogin.body()).as_object().at("token").as_string()};

    // Identity request → pending → self-approved (alice IS the admin here).
    std::fprintf(stderr, "fediverse-e2e: sending identity request\n");
    const auto requested = send(port, http::verb::post, "/api/v1/fediverse/identity", token, "{}");
    std::fprintf(stderr, "fediverse-e2e: identity -> %d\n", requested.result_int());
    REQUIRE(requested.result_int() == 201);
    const std::string actor_id =
        std::string{json::parse(requested.body()).as_object().at("id").as_string()};
    const auto approved =
        send(port, http::verb::patch, "/api/v1/admin/fediverse/actors/" + actor_id, token,
             json::serialize(json::object{{"state", "approved"}}));
    REQUIRE(approved.result_int() == 200);

    // Discovery answers for the approved handle.
    const auto wf = send(port, http::verb::get,
                         "/.well-known/webfinger?resource=acct:alice@test.example", token);
    CHECK(wf.result_int() == 200);
    CHECK(wf.body().find("alice@test.example") != std::string::npos);

    // Follow the loopback peer: resolves WebFinger + actor doc, delivers a
    // signed Follow to the peer's inbox.
    const std::string peer_handle = "eva@127.0.0.1:" + std::to_string(peer.port);
    const std::string peer_actor_url = peer.actor_url;
    const std::string peer_inbox_url = peer.inbox_url;
    const auto followed = send(port, http::verb::post, "/api/v1/fediverse/follows", token,
                               json::serialize(json::object{{"handle", peer_handle}}));
    if (followed.result_int() != 201) {
        std::fprintf(stderr, "follow failed %d: %s\n", followed.result_int(),
                     followed.body().c_str());
    }
    REQUIRE(followed.result_int() == 201);
    CHECK(json::parse(followed.body()).as_object().at("state").as_string() == "pending");

    // The peer received the signed Follow.
    auto received = peer.snapshot();
    REQUIRE(received.size() == 1);
    CHECK(json::parse(received[0]).as_object().at("type").as_string() == "Follow");

    // The peer Accepts: signed with the peer's key, posted to our inbox —
    // exercising our verification path for real.
    const std::string accept_body = json::serialize(
        json::object{{"@context", "https://www.w3.org/ns/activitystreams"},
                     {"id", peer_actor_url + "#accept/1"},
                     {"type", "Accept"},
                     {"actor", peer_actor_url},
                     {"object", json::object{{"type", "Follow"},
                                             {"actor", "https://test.example/users/alice"},
                                             {"object", peer_actor_url}}}});
    const auto digest = ether::sync::httpsig::digest_header(accept_body);
    const auto date = http_date_now();
    const auto signature =
        ether::sync::httpsig::sign_request("post", "/fediverse/inbox", "127.0.0.1:" + port, date,
                                           digest, peer_actor_url + "#main-key", peer.private_pem);
    // Raw POST with Signature/Date/Digest headers (support::send cannot set
    // arbitrary headers, so this mirrors its plumbing with the extras).
    {
        net::io_context req_io;
        beast::tcp_stream stream{req_io};
        stream.connect(net::ip::tcp::resolver{req_io}.resolve("127.0.0.1", port));
        http::request<http::string_body> req{http::verb::post, "/fediverse/inbox", 11};
        req.set(http::field::host, "127.0.0.1:" + port);
        req.set(http::field::date, date);
        req.set("Digest", digest);
        req.set("Signature", signature);
        req.set(http::field::content_type,
                "application/ld+json; profile=\"https://www.w3.org/ns/activitystreams\"");
        req.body() = accept_body;
        req.prepare_payload();
        http::write(stream, req);
        beast::flat_buffer buffer;
        http::response<http::string_body> res;
        http::read(stream, buffer, res);
        REQUIRE(res.result_int() == 202);
        boost::system::error_code ec;
        stream.socket().shutdown(net::ip::tcp::socket::shutdown_both, ec);
    }
    // The Accept flipped the follow to accepted.
    const auto follows_after = send(port, http::verb::get, "/api/v1/fediverse/follows", token);
    CHECK(json::parse(follows_after.body()).as_array()[0].as_object().at("state").as_string() ==
          "accepted");

    // The peer posts a note addressed to alice: it lands on the timeline.
    {
        const std::string note_body = json::serialize(
            json::object{{"@context", "https://www.w3.org/ns/activitystreams"},
                         {"id", peer_actor_url + "/notes/1"},
                         {"type", "Create"},
                         {"actor", peer_actor_url},
                         {"to", json::array{"https://test.example/users/alice"}},
                         {"published", "2026-12-23T12:00:00Z"},
                         {"object", json::object{{"id", peer_actor_url + "/notes/1"},
                                                 {"type", "Note"},
                                                 {"attributedTo", peer_actor_url},
                                                 {"content", "hello from the loopback peer"},
                                                 {"published", "2026-12-23T12:00:00Z"}}}});
        const auto nd = ether::sync::httpsig::digest_header(note_body);
        const auto ndate = http_date_now();
        const auto nsig = ether::sync::httpsig::sign_request(
            "post", "/fediverse/inbox", "127.0.0.1:" + port, ndate, nd,
            peer_actor_url + "#main-key", peer.private_pem);
        net::io_context req_io;
        beast::tcp_stream stream{req_io};
        stream.connect(net::ip::tcp::resolver{req_io}.resolve("127.0.0.1", port));
        http::request<http::string_body> req{http::verb::post, "/fediverse/inbox", 11};
        req.set(http::field::host, "127.0.0.1:" + port);
        req.set(http::field::date, ndate);
        req.set("Digest", nd);
        req.set("Signature", nsig);
        req.set(http::field::content_type,
                "application/ld+json; profile=\"https://www.w3.org/ns/activitystreams\"");
        req.body() = note_body;
        req.prepare_payload();
        http::write(stream, req);
        beast::flat_buffer buffer;
        http::response<http::string_body> res;
        http::read(stream, buffer, res);
        REQUIRE(res.result_int() == 202);
        boost::system::error_code ec;
        stream.socket().shutdown(net::ip::tcp::socket::shutdown_both, ec);
    }
    const auto timeline = send(port, http::verb::get, "/api/v1/fediverse/timeline", token);
    REQUIRE(timeline.result_int() == 200);
    const auto timeline_items = json::parse(timeline.body()).as_array();
    REQUIRE(timeline_items.size() == 1);
    CHECK(timeline_items[0].as_object().at("kind").as_string() == "note");
    CHECK(timeline_items[0].as_object().at("content_html").as_string() ==
          "hello from the loopback peer");

    // The peer follows alice back: signed Follow addressed to alice's actor
    // — this mints a FOLLOWER row on our side.
    {
        const std::string follow_body =
            json::serialize(json::object{{"@context", "https://www.w3.org/ns/activitystreams"},
                                         {"id", peer_actor_url + "#follows/alice"},
                                         {"type", "Follow"},
                                         {"actor", peer_actor_url},
                                         {"object", "https://test.example/users/alice"},
                                         {"to", json::array{"https://test.example/users/alice"}}});
        const auto fd = ether::sync::httpsig::digest_header(follow_body);
        const auto fdate = http_date_now();
        const auto fsig = ether::sync::httpsig::sign_request(
            "post", "/fediverse/inbox", "127.0.0.1:" + port, fdate, fd,
            peer_actor_url + "#main-key", peer.private_pem);
        net::io_context req_io;
        beast::tcp_stream stream{req_io};
        stream.connect(net::ip::tcp::resolver{req_io}.resolve("127.0.0.1", port));
        http::request<http::string_body> req{http::verb::post, "/fediverse/inbox", 11};
        req.set(http::field::host, "127.0.0.1:" + port);
        req.set(http::field::date, fdate);
        req.set("Digest", fd);
        req.set("Signature", fsig);
        req.set(http::field::content_type,
                "application/ld+json; profile=\"https://www.w3.org/ns/activitystreams\"");
        req.body() = follow_body;
        req.prepare_payload();
        http::write(stream, req);
        beast::flat_buffer buffer;
        http::response<http::string_body> res;
        http::read(stream, buffer, res);
        REQUIRE(res.result_int() == 202);
        boost::system::error_code ec;
        stream.socket().shutdown(net::ip::tcp::socket::shutdown_both, ec);
        // The Accept back to the peer lands in its captured inbox.
        REQUIRE(peer.snapshot().size() == 2);
    }

    // Outbound compose: queues one delivery per follower inbox; the pass
    // delivers it signed, and the peer's inbox receives the Create.
    const auto composed =
        send(port, http::verb::post, "/api/v1/fediverse/compose", token,
             json::serialize(json::object{{"content_html", "outbound hello from ether"}}));
    REQUIRE(composed.result_int() == 201);
    CHECK(run(ether::sync::deliver_pending_fediverse(pool, cfg)) == 1);
    received = peer.snapshot();
    REQUIRE(received.size() == 3);
    const auto created = json::parse(received[2]).as_object();
    CHECK(created.at("type").as_string() == "Create");
    CHECK(created.at("object").as_object().at("content").as_string() ==
          "outbound hello from ether");

    io.stop();
    peer.stop();
}
