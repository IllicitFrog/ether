// Messages spaces: conversations, notifications and blocks.

#include <boost/json.hpp>
#include <catch2/catch_test_macros.hpp>

#include <set>

#include "native_support.hpp"

namespace {

namespace beast = boost::beast;
namespace http = beast::http;
namespace net = boost::asio;
namespace json = boost::json;

using ether::test::body_request;
using ether::test::body_response;
using ether::test::kSpkiA;
using ether::test::kSpkiB;
using ether::test::kSpkiC;
using ether::test::login_token;
using ether::test::make_zip;
using ether::test::make_zip_mixed;
using ether::test::native_env;
using ether::test::native_stack;
using ether::test::send;
using ether::test::send_raw;
using ether::test::send_with_headers;
using ether::test::temp_dir;
using ether::test::upload_file;

} // namespace

TEST_CASE("native spaces: messages, notifications and blocks") {
    native_env env;
    auto& pool = env.pool;
    native_stack& s = env.stack;
    std::string& token = env.token;
    REQUIRE(send(s.port, http::verb::post, "/api/v1/auth/register", "",
                 json::serialize(json::object{{"username", "msg-a"}, {"password", "msg pass 1"}}))
                .result_int() == 201);
    REQUIRE(send(s.port, http::verb::post, "/api/v1/auth/register", "",
                 json::serialize(json::object{{"username", "msg-b"}, {"password", "msg pass 2"}}))
                .result_int() == 201);
    const std::string alice = login_token(s.port, "msg-a", "msg pass 1");
    const std::string bob = login_token(s.port, "msg-b", "msg pass 2");
    REQUIRE(!alice.empty());
    REQUIRE(!bob.empty());
    const std::string alice_id =
        std::string{json::parse(send(s.port, http::verb::get, "/api/v1/me", alice).body())
                        .as_object()
                        .at("id")
                        .as_string()};
    const std::string bob_id =
        std::string{json::parse(send(s.port, http::verb::get, "/api/v1/me", bob).body())
                        .as_object()
                        .at("id")
                        .as_string()};

    // No chat key, no conversation: both sides register one (opaque blobs
    // here — the crypto is pinned in the client crypto tests).
    REQUIRE(send(s.port, http::verb::put, "/api/v1/chat/identity", alice,
                 json::serialize(json::object{
                     {"public_key", json::string(kSpkiA)}, {"blob", "YQ=="}, {"iv", "aTE="}}))
                .result_int() == 200);
    REQUIRE(send(s.port, http::verb::put, "/api/v1/chat/identity", bob,
                 json::serialize(json::object{
                     {"public_key", json::string(kSpkiB)}, {"blob", "Yg=="}, {"iv", "aTI="}}))
                .result_int() == 200);

    // DM created, then reused on the second attempt.
    const auto convo = send(s.port, http::verb::post, "/api/v1/messages", alice,
                            json::serialize(json::object{{"member_ids", json::array{bob_id}}}));
    REQUIRE(convo.result_int() == 201);
    const std::string cid = std::string{json::parse(convo.body()).as_object().at("id").as_string()};
    CHECK(send(s.port, http::verb::post, "/api/v1/messages", alice,
               json::serialize(json::object{{"member_ids", json::array{bob_id}}}))
              .result_int() == 200);

    // A send needs a current era: real clients seed era 0 right after the
    // create, and a bagless conversation refuses messages (they would be
    // sealed-on-arrival under a vacuous era 0).
    CHECK(send(s.port, http::verb::post, "/api/v1/messages/" + cid, alice,
               json::serialize(json::object{{"body", "aGV5IHRoZXJl"}, {"iv", "aXZ2"}}))
              .result_int() == 400);
    REQUIRE(send(s.port, http::verb::put, "/api/v1/conversations/" + cid + "/keys", alice,
                 json::serialize(json::object{
                     {"bags",
                      json::array{
                          json::object{{"user_id", alice_id}, {"blob", "QQ=="}, {"iv", "MQ=="}},
                          json::object{{"user_id", bob_id}, {"blob", "Qg=="}, {"iv", "Mg=="}}}}}))
                .result_int() == 200);

    // Messages flow both ways as opaque blobs; the recipient sees an
    // unread count and never any plaintext in the summary.
    REQUIRE(send(s.port, http::verb::post, "/api/v1/messages/" + cid, alice,
                 json::serialize(json::object{{"body", "aGV5IHRoZXJl"}, {"iv", "aXZ2"}}))
                .result_int() == 201);
    const auto bob_convos =
        json::parse(send(s.port, http::verb::get, "/api/v1/messages", bob).body()).as_array();
    REQUIRE(bob_convos.size() == 1);
    CHECK(bob_convos.at(0).as_object().at("unread").as_int64() == 1);
    // The list carries no body preview at all — bodies are ciphertext.
    CHECK(!bob_convos.at(0).as_object().contains("last_body"));

    // Presence rides session activity: alice just acted, so she is online
    // to bob; past the away window the dot clears to 'away', then offline.
    // An explicit app report (POST /api/v1/presence) wins over the ladder
    // while fresh — even against fresh sync traffic.
    {
        const auto member_of = [&](const json::value& convos,
                                   const std::string& needle) -> std::string {
            for (const auto& m : convos.as_array().at(0).as_object().at("members").as_array()) {
                if (m.as_object().at("id").as_string() == needle) {
                    return std::string{m.as_object().at("presence").as_string()};
                }
            }
            return "missing";
        };
        CHECK(member_of(bob_convos, alice_id) == "online");
        ether::test::run(pool.exec("UPDATE sessions SET last_used_at = "
                                   "now() - interval '10 minutes' WHERE user_id = '" +
                                   alice_id + "'"));
        const auto away_convos =
            json::parse(send(s.port, http::verb::get, "/api/v1/messages", bob).body());
        CHECK(member_of(away_convos, alice_id) == "away");
        ether::test::run(pool.exec("UPDATE sessions SET last_used_at = NULL "
                                   "WHERE user_id = '" +
                                   alice_id + "'"));
        const auto gone_convos =
            json::parse(send(s.port, http::verb::get, "/api/v1/messages", bob).body());
        CHECK(member_of(gone_convos, alice_id) == "");

        // Away report beats fresh sync stamps...
        REQUIRE(send(s.port, http::verb::post, "/api/v1/presence", alice,
                     json::serialize(json::object{{"status", "away"}}))
                    .result_int() == 200);
        REQUIRE(send(s.port, http::verb::post, "/api/v1/messages/" + cid, alice,
                     json::serialize(json::object{{"body", "c3RhbXA="}, {"iv", "aXZ2"}}))
                    .result_int() == 201);
        const auto away_override =
            json::parse(send(s.port, http::verb::get, "/api/v1/messages", bob).body());
        CHECK(member_of(away_override, alice_id) == "away");
        CHECK(send(s.port, http::verb::post, "/api/v1/presence", alice,
                   json::serialize(json::object{{"status", "bogus"}}))
                  .result_int() == 400);
        // ...until a newer online report replaces it.
        REQUIRE(send(s.port, http::verb::post, "/api/v1/presence", alice,
                     json::serialize(json::object{{"status", "online"}}))
                    .result_int() == 200);
        const auto online_override =
            json::parse(send(s.port, http::verb::get, "/api/v1/messages", bob).body());
        CHECK(member_of(online_override, alice_id) == "online");
        // A stale override decays to the session ladder: with the
        // reporter gone (no sessions), the dot clears.
        ether::test::run(pool.exec("UPDATE users SET presence_at = "
                                   "now() - interval '31 minutes' WHERE id = '" +
                                   alice_id + "'"));
        ether::test::run(pool.exec("UPDATE sessions SET last_used_at = NULL WHERE user_id = '" +
                                   alice_id + "'"));
        const auto decayed =
            json::parse(send(s.port, http::verb::get, "/api/v1/messages", bob).body());
        CHECK(member_of(decayed, alice_id) == "");
        REQUIRE(send(s.port, http::verb::post, "/api/v1/presence", alice,
                     json::serialize(json::object{{"status", "online"}}))
                    .result_int() == 200);
    }
    // The recipient was notified about the message.
    {
        const auto notes =
            json::parse(send(s.port, http::verb::get, "/api/v1/notifications", bob).body())
                .as_array();
        REQUIRE(notes.size() >= 1);
        CHECK(notes.at(0).as_object().at("kind").as_string() == "message");
        CHECK(notes.at(0).as_object().at("body").as_string().empty());
    }
    REQUIRE(send(s.port, http::verb::post, "/api/v1/messages/" + cid + "/read", bob, "{}")
                .result_int() == 200);
    const auto after_read =
        json::parse(send(s.port, http::verb::get, "/api/v1/messages", bob).body()).as_array();
    CHECK(after_read.at(0).as_object().at("unread").as_int64() == 0);
    // Reading consumed the message notification, and the sender sees the
    // read receipt (read_at) to draw the seen check from.
    {
        const auto notes =
            json::parse(send(s.port, http::verb::get, "/api/v1/notifications", bob).body())
                .as_array();
        bool message_note = false;
        for (const auto& note : notes) {
            if (note.as_object().at("kind").as_string() == "message")
                message_note = true;
        }
        CHECK(!message_note);
    }
    // Chat notifications default on; muting chat stops them entirely.
    const auto count_message_notes = [&](const std::string& who) {
        int seen = 0;
        for (const auto& note :
             json::parse(send(s.port, http::verb::get, "/api/v1/notifications", who).body())
                 .as_array()) {
            if (note.as_object().at("kind").as_string() == "message")
                seen += 1;
        }
        return seen;
    };
    REQUIRE(send(s.port, http::verb::put, "/api/v1/notifications/prefs", bob,
                 json::serialize(json::object{{"chat", false}}))
                .result_int() == 200);
    REQUIRE(send(s.port, http::verb::post, "/api/v1/messages/" + cid, alice,
                 json::serialize(json::object{{"body", "bXV0ZWQ="}, {"iv", "aXZ2"}}))
                .result_int() == 201);
    CHECK(count_message_notes(bob) == 0);
    REQUIRE(send(s.port, http::verb::put, "/api/v1/notifications/prefs", bob,
                 json::serialize(json::object{{"chat", true}}))
                .result_int() == 200);
    REQUIRE(send(s.port, http::verb::post, "/api/v1/messages/" + cid, alice,
                 json::serialize(json::object{{"body", "dW5tdXRlZA=="}, {"iv", "aXZ2"}}))
                .result_int() == 201);
    CHECK(count_message_notes(bob) == 1);
    {
        const auto alice_convos =
            json::parse(send(s.port, http::verb::get, "/api/v1/messages", alice).body()).as_array();
        const auto members = alice_convos.at(0).as_object().at("members").as_array();
        bool bob_read = false;
        for (const auto& member : members) {
            if (member.as_object().at("id").as_string() == bob_id &&
                !member.as_object().at("read_at").as_string().empty()) {
                bob_read = true;
            }
        }
        CHECK(bob_read);
    }

    // Strangers cannot read the conversation.
    CHECK(send(s.port, http::verb::get, "/api/v1/messages/" + cid, token).result_int() == 404);

    // Blocking cuts everything off: DM replies, new DMs, reshares.
    REQUIRE(send(s.port, http::verb::post, "/api/v1/blocks", bob,
                 json::serialize(json::object{{"username", "msg-a"}}))
                .result_int() == 201);
    CHECK(send(s.port, http::verb::post, "/api/v1/messages/" + cid, alice,
               json::serialize(json::object{{"body", "eW91IHRoZXJlPw=="}, {"iv", "aXZ2"}}))
              .result_int() == 403);
    CHECK(send(s.port, http::verb::post, "/api/v1/messages", alice,
               json::serialize(json::object{{"member_ids", json::array{bob_id}}}))
              .result_int() == 403);
    const std::string sid = std::string{
        json::parse(send(s.port, http::verb::post, "/api/v1/spaces", alice,
                         json::serialize(json::object{{"name", "BlockedShare"}, {"kind", "files"}}))
                        .body())
            .as_object()
            .at("id")
            .as_string()};
    CHECK(send(s.port, http::verb::post, "/api/v1/grants", alice,
               json::serialize(json::object{{"space_id", sid},
                                            {"principal_type", "user"},
                                            {"principal", "msg-b"},
                                            {"role", "viewer"}}))
              .result_int() == 403);
    // Unblock restores sharing…
    REQUIRE(send(s.port, http::verb::delete_, "/api/v1/blocks/" + alice_id, bob).result_int() ==
            204);
    CHECK(send(s.port, http::verb::post, "/api/v1/grants", alice,
               json::serialize(json::object{{"space_id", sid},
                                            {"principal_type", "user"},
                                            {"principal", "msg-b"},
                                            {"role", "viewer"}}))
              .result_int() == 201);
    // …and the share invitation arrived with it — share notices always
    // deliver (they are how you learn a space exists) even though the
    // space itself starts notification-muted.
    const auto bob_notes =
        json::parse(send(s.port, http::verb::get, "/api/v1/notifications", bob).body()).as_array();
    bool saw_space_note = false;
    std::string note_id;
    for (const auto& note : bob_notes) {
        if (note.as_object().at("kind").as_string() == "space") {
            saw_space_note = true;
            note_id = std::string{note.as_object().at("id").as_string()};
        }
    }
    CHECK(saw_space_note);
    // Opening the shared space consumes the share notification, single
    // delete removes one row, and clearing removes the rest.
    REQUIRE(send(s.port, http::verb::get, "/api/v1/spaces/" + sid, bob).result_int() == 200);
    {
        const auto notes =
            json::parse(send(s.port, http::verb::get, "/api/v1/notifications", bob).body())
                .as_array();
        bool space_note = false;
        for (const auto& note : notes) {
            if (note.as_object().at("kind").as_string() == "space")
                space_note = true;
        }
        CHECK(!space_note);
    }
    REQUIRE(
        send(s.port, http::verb::delete_, "/api/v1/notifications/" + note_id, bob).result_int() ==
        404); // already consumed above
    // Seed a guaranteed leftover (a fresh share notification) so the
    // per-item delete path always runs instead of only when earlier
    // traffic happens to leave one behind.
    const auto probe = send(s.port, http::verb::post, "/api/v1/spaces", alice,
                            json::serialize(json::object{{"name", "note-probe"}}));
    REQUIRE(probe.result_int() == 201);
    const std::string probe_sid =
        std::string{json::parse(probe.body()).as_object().at("id").as_string()};
    REQUIRE(send(s.port, http::verb::post, "/api/v1/grants", alice,
                 json::serialize(json::object{{"space_id", probe_sid},
                                              {"principal_type", "user"},
                                              {"principal", "msg-b"},
                                              {"role", "viewer"}}))
                .result_int() == 201);
    const auto remaining =
        json::parse(send(s.port, http::verb::get, "/api/v1/notifications", bob).body()).as_array();
    REQUIRE(!remaining.empty());
    const std::string leftover = std::string{remaining.at(0).as_object().at("id").as_string()};
    REQUIRE(
        send(s.port, http::verb::delete_, "/api/v1/notifications/" + leftover, bob).result_int() ==
        204);
    // Someone else's notification is not theirs to delete.
    CHECK(send(s.port, http::verb::delete_, "/api/v1/notifications/" + leftover, alice)
              .result_int() == 404);
    REQUIRE(send(s.port, http::verb::delete_, "/api/v1/notifications", bob).result_int() == 204);
    CHECK(json::parse(send(s.port, http::verb::get, "/api/v1/notifications", bob).body())
              .as_array()
              .empty());
}

// Direct repo-call harness for history/era tests: two users, chat identities and
// a DM conversation (send_message refuses bagless conversations — an era is seeded).
struct chat_fixture {
    native_env env;
    std::string alice;
    std::string bob;
    std::string alice_id;
    std::string bob_id;
    ether::auth::user actor;
    std::string cid;

    chat_fixture(const char* suffix) {
        auto& pool = env.pool;
        native_stack& s = env.stack;
        const std::string name_a = std::string{"hist-a-"} + suffix;
        const std::string name_b = std::string{"hist-b-"} + suffix;
        const std::string pass_a = std::string{"hist pass "} + suffix + " a";
        const std::string pass_b = std::string{"hist pass "} + suffix + " b";
        REQUIRE(send(s.port, http::verb::post, "/api/v1/auth/register", "",
                     json::serialize(json::object{{"username", name_a}, {"password", pass_a}}))
                    .result_int() == 201);
        REQUIRE(send(s.port, http::verb::post, "/api/v1/auth/register", "",
                     json::serialize(json::object{{"username", name_b}, {"password", pass_b}}))
                    .result_int() == 201);
        alice = login_token(s.port, name_a, pass_a);
        bob = login_token(s.port, name_b, pass_b);
        REQUIRE(!alice.empty());
        REQUIRE(!bob.empty());
        alice_id =
            std::string{json::parse(send(s.port, http::verb::get, "/api/v1/me", alice).body())
                            .as_object()
                            .at("id")
                            .as_string()};
        bob_id = std::string{json::parse(send(s.port, http::verb::get, "/api/v1/me", bob).body())
                                 .as_object()
                                 .at("id")
                                 .as_string()};
        REQUIRE(send(s.port, http::verb::put, "/api/v1/chat/identity", alice,
                     json::serialize(json::object{
                         {"public_key", json::string(kSpkiA)}, {"blob", "YQ=="}, {"iv", "aTE="}}))
                    .result_int() == 200);
        REQUIRE(send(s.port, http::verb::put, "/api/v1/chat/identity", bob,
                     json::serialize(json::object{
                         {"public_key", json::string(kSpkiB)}, {"blob", "Yg=="}, {"iv", "aTI="}}))
                    .result_int() == 200);
        actor = ether::auth::user{.id = alice_id, .username = name_a};
        bool existing = false;
        const auto convo = ether::test::run(
            ether::sync::create_conversation(pool, actor, {bob_id}, "", &existing));
        cid = convo.id;
        seed_era();
    }

    // Wraps both members for a fresh era; replace cuts prior eras.
    int seed_era() {
        ether::sync::key_bag bag_a{.user_id = alice_id,
                                   .wrapped_by = alice_id,
                                   .wrapped_by_key = "",
                                   .blob = "QQ==",
                                   .iv = "MQ=="};
        ether::sync::key_bag bag_b{.user_id = bob_id,
                                   .wrapped_by = alice_id,
                                   .wrapped_by_key = "",
                                   .blob = "Qg==",
                                   .iv = "Mg=="};
        return ether::test::run(ether::sync::put_conversation_keys(
            env.pool, actor, cid, {{alice_id, bag_a}, {bob_id, bag_b}}, "replace"));
    }
};

TEST_CASE("native spaces: chat history serves the newest 500 with a before cursor") {
    chat_fixture fx{"1"};
    auto& pool = fx.env.pool;
    // Direct repo sends: HTTP round trips would dominate a 505-message loop.
    for (int i = 0; i < 505; ++i) {
        (void)ether::test::run(
            ether::sync::send_message(pool, fx.actor, fx.cid, "m" + std::to_string(i), "aXY="));
    }
    // Distinct, ordered timestamps: rapid sends can share a microsecond, making the
    // LIMIT-500 boundary non-deterministic; rn 0 takes the backdated floor (+, not -).
    ether::test::run(
        pool.exec("WITH numbered AS (SELECT id, row_number() OVER (ORDER BY created_at) - 1 AS rn "
                  "FROM messages WHERE conversation_id = '" +
                  fx.cid +
                  "') UPDATE messages m SET created_at = now() - interval '2 hours' "
                  "+ (n.rn * interval '1 second') FROM numbered n WHERE m.id = n.id"));

    const auto page1 = ether::test::run(ether::sync::list_messages(pool, fx.actor, fx.cid));
    REQUIRE(page1.size() == 500);
    // Newest 500, ascending: m5 (the boundary) opens and m504 closes.
    CHECK(page1.front().body == "m5");
    CHECK(page1.back().body == "m504");
    for (std::size_t i = 1; i < page1.size(); ++i) {
        REQUIRE(page1[i - 1].created_at <= page1[i].created_at);
    }

    // `before` pages the older ones back in, still ascending.
    const auto page2 = ether::test::run(
        ether::sync::list_messages(pool, fx.actor, fx.cid, page1.front().created_at));
    REQUIRE(page2.size() == 5);
    CHECK(page2.front().body == "m0");
    CHECK(page2.back().body == "m4");
    for (std::size_t i = 1; i < page2.size(); ++i) {
        REQUIRE(page2[i - 1].created_at <= page2[i].created_at);
    }
    // The two pages tile the history without overlap.
    std::set<std::string> ids;
    for (const auto& m : page1) {
        ids.insert(m.id);
    }
    for (const auto& m : page2) {
        REQUIRE(ids.insert(m.id).second);
    }
    CHECK(ids.size() == 505);
}

TEST_CASE("native spaces: attachments remember their key era") {
    chat_fixture fx{"2"};
    native_stack& s = fx.env.stack;
    const auto upload = [&](const char* suffix, const json::value& era) {
        json::object body{{"name", std::string{"f"} + suffix},
                          {"mime", "application/octet-stream"},
                          {"iv", "aXY="},
                          {"data", "AA=="}};
        if (!era.is_null()) {
            body["key_generation"] = era;
        }
        return send(s.port, http::verb::post, "/api/v1/chat/" + fx.cid + "/attachments", fx.alice,
                    json::serialize(body));
    };
    // Sealed under era 0; the keys are then replaced with a hard cut to era 1.
    const auto sealed_old = upload("-era0", json::value{0});
    REQUIRE(sealed_old.result_int() == 201);
    const int new_era = fx.seed_era();
    REQUIRE(new_era == 1);

    // The cut era's bags are gone: claiming the attachment would ship a file
    // nobody can ever decrypt, so the send is refused.
    const std::string old_id =
        std::string{json::parse(sealed_old.body()).as_object().at("id").as_string()};
    const auto refused =
        send(s.port, http::verb::post, "/api/v1/messages/" + fx.cid, fx.alice,
             json::serialize(
                 json::object{{"body", "Ym9keQ=="}, {"iv", "aXY="}, {"attachment_id", old_id}}));
    REQUIRE(refused.result_int() == 400);
    CHECK(std::string{json::parse(refused.body()).as_object().at("detail").as_string()}.find(
              "key era") != std::string::npos);

    // A legacy NULL-era attachment (uploaded before eras were recorded) and
    // a current-era attachment both send fine, exposing their era (null / 1).
    const auto legacy = upload("-legacy", json::value{});
    REQUIRE(legacy.result_int() == 201);
    const auto current = upload("-era1", json::value{new_era});
    REQUIRE(current.result_int() == 201);
    const std::string legacy_id =
        std::string{json::parse(legacy.body()).as_object().at("id").as_string()};
    const std::string current_id =
        std::string{json::parse(current.body()).as_object().at("id").as_string()};
    for (const std::string& aid : {legacy_id, current_id}) {
        const auto sent = send(s.port, http::verb::post, "/api/v1/messages/" + fx.cid, fx.alice,
                               json::serialize(json::object{
                                   {"body", "Ym9keQ=="}, {"iv", "aXY="}, {"attachment_id", aid}}));
        REQUIRE(sent.result_int() == 201);
    }
    const auto history =
        json::parse(send(s.port, http::verb::get, "/api/v1/messages/" + fx.cid, fx.alice).body())
            .as_array();
    REQUIRE(history.size() == 2);
    CHECK(history.at(0)
              .as_object()
              .at("attachment")
              .as_object()
              .at("attachment_key_generation")
              .is_null());
    CHECK(history.at(1)
              .as_object()
              .at("attachment")
              .as_object()
              .at("attachment_key_generation")
              .as_int64() == new_era);
}
