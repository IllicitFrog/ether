// Messages spaces: chat end-to-end encryption — identities and
// conversation key eras.

#include <boost/beast/websocket.hpp>
#include <boost/json.hpp>
#include <catch2/catch_test_macros.hpp>

#include <iostream>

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

TEST_CASE("native spaces: chat e2ee: identities and key eras") {
    native_env env;
    native_stack& s = env.stack;
    for (const auto& [user, password] :
         std::array{std::pair{"e2ee-a", "e2ee pass 1"}, std::pair{"e2ee-b", "e2ee pass 2"},
                    std::pair{"e2ee-c", "e2ee pass 3"}}) {
        REQUIRE(send(s.port, http::verb::post, "/api/v1/auth/register", "",
                     json::serialize(json::object{{"username", user}, {"password", password}}))
                    .result_int() == 201);
    }
    const std::string alice = login_token(s.port, "e2ee-a", "e2ee pass 1");
    const std::string bob = login_token(s.port, "e2ee-b", "e2ee pass 2");
    const std::string carol = login_token(s.port, "e2ee-c", "e2ee pass 3");
    REQUIRE(!alice.empty());
    REQUIRE(!bob.empty());
    REQUIRE(!carol.empty());
    const auto me_id = [&](const std::string& who) {
        return std::string{json::parse(send(s.port, http::verb::get, "/api/v1/me", who).body())
                               .as_object()
                               .at("id")
                               .as_string()};
    };
    const std::string alice_id = me_id(alice);
    const std::string bob_id = me_id(bob);
    const std::string carol_id = me_id(carol);

    // Identity: 404 before creation, opaque round-trip, re-seal overwrites.
    CHECK(send(s.port, http::verb::get, "/api/v1/chat/identity", alice).result_int() == 404);
    REQUIRE(send(s.port, http::verb::put, "/api/v1/chat/identity", alice,
                 json::serialize(json::object{
                     {"public_key", json::string(kSpkiA)}, {"blob", "YmxvYjE="}, {"iv", "aXYx"}}))
                .result_int() == 200);
    auto identity =
        json::parse(send(s.port, http::verb::get, "/api/v1/chat/identity", alice).body())
            .as_object();
    CHECK(identity.at("public_key").as_string() == kSpkiA);
    CHECK(identity.at("blob").as_string() == "YmxvYjE=");
    // A vault rekey re-seals the same public key under the new vault key.
    REQUIRE(send(s.port, http::verb::put, "/api/v1/chat/identity", alice,
                 json::serialize(json::object{
                     {"public_key", json::string(kSpkiA)}, {"blob", "YmxvYjI="}, {"iv", "aXYy"}}))
                .result_int() == 200);
    identity = json::parse(send(s.port, http::verb::get, "/api/v1/chat/identity", alice).body())
                   .as_object();
    CHECK(identity.at("blob").as_string() == "YmxvYjI=");
    CHECK(send(s.port, http::verb::put, "/api/v1/chat/identity", bob,
               json::serialize(json::object{{"public_key", ""}, {"blob", "Yg=="}, {"iv", "dg=="}}))
              .result_int() == 400);
    // Chat keys are always vault-sealed: no device-only identities.
    CHECK(send(s.port, http::verb::put, "/api/v1/chat/identity", bob,
               json::serialize(json::object{
                   {"public_key", json::string(kSpkiB)}, {"blob", ""}, {"iv", "aXYx"}}))
              .result_int() == 400);
    CHECK(send(s.port, http::verb::put, "/api/v1/chat/identity", bob,
               json::serialize(json::object{
                   {"public_key", json::string(kSpkiB)}, {"blob", "Yg=="}, {"iv", ""}}))
              .result_int() == 400);
    // Only real ECDH P-256 SPKIs register: junk keys would fail at every
    // peer's importKey and poison the member list.
    CHECK(send(s.port, http::verb::put, "/api/v1/chat/identity", bob,
               json::serialize(
                   json::object{{"public_key", "cHViLWI="}, {"blob", "Yg=="}, {"iv", "aXYx"}}))
              .result_int() == 400);
    REQUIRE(send(s.port, http::verb::put, "/api/v1/chat/identity", bob,
                 json::serialize(json::object{
                     {"public_key", json::string(kSpkiB)}, {"blob", "YmxvYg=="}, {"iv", "aXZ2"}}))
                .result_int() == 200);

    // Conversation: nobody messages an account without a chat key.
    CHECK(send(s.port, http::verb::post, "/api/v1/messages", alice,
               json::serialize(json::object{{"member_ids", json::array{carol_id}}}))
              .result_int() == 404);
    const std::string cid = std::string{
        json::parse(send(s.port, http::verb::post, "/api/v1/messages", alice,
                         json::serialize(json::object{{"member_ids", json::array{bob_id}}}))
                        .body())
            .as_object()
            .at("id")
            .as_string()};
    const auto member_keys =
        json::parse(
            send(s.port, http::verb::get, "/api/v1/conversations/" + cid + "/member-keys", alice)
                .body())
            .as_array();
    REQUIRE(member_keys.size() == 2);
    CHECK(send(s.port, http::verb::get, "/api/v1/conversations/" + cid + "/member-keys", carol)
              .result_int() == 404);
    CHECK(send(s.port, http::verb::get, "/api/v1/conversations/" + cid + "/keys", carol)
              .result_int() == 404);
    // Adding a keyless member is refused the same way.
    CHECK(send(s.port, http::verb::post, "/api/v1/messages/" + cid + "/members", alice,
               json::serialize(json::object{{"user_id", carol_id}}))
              .result_int() == 404);
    REQUIRE(send(s.port, http::verb::put, "/api/v1/chat/identity", carol,
                 json::serialize(json::object{
                     {"public_key", json::string(kSpkiC)}, {"blob", "Y2Fyb2w="}, {"iv", "aXZj"}}))
                .result_int() == 200);

    // Key eras: replace seeds era 0, extend appends era 1 keeping the old
    // wraps, replace hard-cuts everything but the new era. The server
    // numbers eras and echoes the one it assigned.
    const auto bags =
        json::array{json::object{{"user_id", alice_id}, {"blob", "QQ=="}, {"iv", "MQ=="}},
                    json::object{{"user_id", bob_id}, {"blob", "Qg=="}, {"iv", "Mg=="}}};
    const auto put_keys = [&](const std::string& who, const json::value& body) {
        return send(s.port, http::verb::put, "/api/v1/conversations/" + cid + "/keys", who,
                    json::serialize(body));
    };
    const auto stale_of = [&](const std::string& who) {
        for (const auto& c :
             json::parse(send(s.port, http::verb::get, "/api/v1/messages", who).body())
                 .as_array()) {
            if (c.as_object().at("id").as_string() == cid) {
                return c.as_object().at("keys_stale").as_bool();
            }
        }
        return false;
    };
    auto res = put_keys(alice, json::object{{"bags", bags}});
    REQUIRE(res.result_int() == 200);
    CHECK(json::parse(res.body()).as_object().at("generation").as_int64() == 0);
    // Each bag carries its wrapper's public key: members unwrap eras whose
    // wrapper has left without depending on the member list.
    auto with_wrapper_key =
        json::parse(
            send(s.port, http::verb::get, "/api/v1/conversations/" + cid + "/keys", bob).body())
            .as_array();
    REQUIRE(with_wrapper_key.size() == 2);
    CHECK(with_wrapper_key.at(0).as_object().at("wrapped_by_key").as_string() == kSpkiA);
    CHECK(put_keys(bob, json::object{{"bags", json::array{json::object{{"user_id", carol_id},
                                                                       {"blob", "Qw=="},
                                                                       {"iv", "Mw=="}}}}})
              .result_int() == 400); // non-member target
    // Coverage: partial or duplicated writes would lock someone out of
    // the new era, so any mode is refused unless bags map 1:1 to members.
    CHECK(put_keys(alice, json::object{{"bags", json::array{bags.at(0)}}}).result_int() == 400);
    CHECK(put_keys(alice,
                   json::object{{"bags", json::array{bags.at(0), bags.at(0)}}, {"mode", "extend"}})
              .result_int() == 400);
    res = put_keys(alice, json::object{{"bags", bags}, {"mode", "extend"}});
    REQUIRE(res.result_int() == 200);
    CHECK(json::parse(res.body()).as_object().at("generation").as_int64() == 1);
    auto bob_bags =
        json::parse(
            send(s.port, http::verb::get, "/api/v1/conversations/" + cid + "/keys", bob).body())
            .as_array();
    REQUIRE(bob_bags.size() == 4); // both eras kept: history survives adds
    CHECK(bob_bags.at(0).as_object().at("generation").as_int64() == 0);
    CHECK(bob_bags.at(2).as_object().at("generation").as_int64() == 1);
    CHECK(bob_bags.at(0).as_object().at("wrapped_by").as_string() == alice_id);
    res = put_keys(alice, json::object{{"bags", bags}, {"mode", "replace"}});
    REQUIRE(res.result_int() == 200);
    CHECK(json::parse(res.body()).as_object().at("generation").as_int64() == 2);
    bob_bags =
        json::parse(
            send(s.port, http::verb::get, "/api/v1/conversations/" + cid + "/keys", bob).body())
            .as_array();
    REQUIRE(bob_bags.size() == 2); // the hard cut: only the new era remains
    CHECK(bob_bags.at(0).as_object().at("generation").as_int64() == 2);
    CHECK(put_keys(alice, json::object{{"bags", bags}, {"mode", "wat"}}).result_int() == 400);

    // Messages are opaque blobs end to end; iv is mandatory and each one
    // carries the era its sender sealed it under.
    CHECK(send(s.port, http::verb::post, "/api/v1/messages/" + cid, alice,
               json::serialize(json::object{{"body", "no iv"}}))
              .result_int() == 400);
    CHECK(send(s.port, http::verb::post, "/api/v1/messages/" + cid, alice,
               json::serialize(json::object{
                   {"body", "c3VwZXIgc2VjcmV0"}, {"iv", "aXY5"}, {"key_generation", 99}}))
              .result_int() == 400); // no such era
    // A stale era cannot send either: the replace cut deleted eras 0 and
    // 1, so ciphertext tagged them would be unreadable forever.
    CHECK(send(s.port, http::verb::post, "/api/v1/messages/" + cid, alice,
               json::serialize(
                   json::object{{"body", "c3RhbGU="}, {"iv", "aXY1"}, {"key_generation", 1}}))
              .result_int() == 400);
    CHECK(send(s.port, http::verb::post, "/api/v1/messages/" + cid, alice,
               json::serialize(
                   json::object{{"body", "c3RhbGU="}, {"iv", "aXY1"}, {"key_generation", 0}}))
              .result_int() == 400);
    REQUIRE(send(s.port, http::verb::post, "/api/v1/messages/" + cid, alice,
                 json::serialize(json::object{
                     {"body", "c3VwZXIgc2VjcmV0"}, {"iv", "aXY5"}, {"key_generation", 2}}))
                .result_int() == 201);
    // Omitted key_generation (the tray) lands on the current era.
    REQUIRE(send(s.port, http::verb::post, "/api/v1/messages/" + cid, bob,
                 json::serialize(json::object{{"body", "Ym9iIHNheXM="}, {"iv", "aXY4"}}))
                .result_int() == 201);

    // Group growth: add a member, then rotate — the newcomer is wrapped
    // only for the fresh era (no history); the add flags the eras stale
    // until a key holder rotates.
    REQUIRE(send(s.port, http::verb::post, "/api/v1/messages/" + cid + "/members", alice,
                 json::serialize(json::object{{"user_id", carol_id}}))
                .result_int() == 200);
    CHECK(stale_of(alice));
    CHECK(stale_of(bob));
    const auto grown_keys = json::parse(send(s.port, http::verb::get,
                                             "/api/v1/conversations/" + cid + "/member-keys", alice)
                                            .body())
                                .as_array();
    REQUIRE(grown_keys.size() == 3);
    const auto extend_bags =
        json::array{json::object{{"user_id", alice_id}, {"blob", "QQ=="}, {"iv", "MQ=="}},
                    json::object{{"user_id", bob_id}, {"blob", "Qg=="}, {"iv", "Mg=="}},
                    json::object{{"user_id", carol_id}, {"blob", "Qw=="}, {"iv", "Mw=="}}};
    res = put_keys(alice, json::object{{"bags", extend_bags}, {"mode", "extend"}});
    REQUIRE(res.result_int() == 200);
    CHECK(json::parse(res.body()).as_object().at("generation").as_int64() == 3);
    CHECK(!stale_of(alice)); // the covered rotation cleared the flag
    CHECK(!stale_of(bob));
    bob_bags =
        json::parse(
            send(s.port, http::verb::get, "/api/v1/conversations/" + cid + "/keys", bob).body())
            .as_array();
    REQUIRE(bob_bags.size() == 5); // era 2 (2 bags) + era 3 (3 bags)
    CHECK(bob_bags.at(0).as_object().at("generation").as_int64() == 2);
    CHECK(bob_bags.at(2).as_object().at("generation").as_int64() == 3);
    // The pre-extend era no longer sends; the extended one does.
    CHECK(send(s.port, http::verb::post, "/api/v1/messages/" + cid, alice,
               json::serialize(
                   json::object{{"body", "c3RhbGU="}, {"iv", "aXY1"}, {"key_generation", 2}}))
              .result_int() == 400);
    REQUIRE(send(s.port, http::verb::post, "/api/v1/messages/" + cid, alice,
                 json::serialize(json::object{{"body", "Zm9yIGNhcm9s"}, {"iv", "aXY2"}}))
                .result_int() == 201);

    // A conversation with no key bags has no current era: a send would be
    // sealed-on-arrival (vacuous era 0 nothing can unwrap), so both the
    // tagged and the omitted-generation forms are refused. The grown group
    // holds both users but is not their DM: the create makes a fresh one.
    const std::string bare_cid = std::string{
        json::parse(send(s.port, http::verb::post, "/api/v1/messages", alice,
                         json::serialize(json::object{{"member_ids", json::array{carol_id}}}))
                        .body())
            .as_object()
            .at("id")
            .as_string()};
    CHECK(bare_cid != cid);
    CHECK(send(s.port, http::verb::post, "/api/v1/messages/" + bare_cid, alice,
               json::serialize(
                   json::object{{"body", "c2VhbGVk"}, {"iv", "aXY3"}, {"key_generation", 0}}))
              .result_int() == 400);
    CHECK(send(s.port, http::verb::post, "/api/v1/messages/" + bare_cid, alice,
               json::serialize(json::object{{"body", "c2VhbGVk"}, {"iv", "aXY3"}}))
              .result_int() == 400);
    const auto rows =
        json::parse(send(s.port, http::verb::get, "/api/v1/messages/" + cid, bob).body())
            .as_array();
    REQUIRE(rows.size() == 3);
    CHECK(rows.at(0).as_object().at("body").as_string() == "c3VwZXIgc2VjcmV0");
    CHECK(rows.at(0).as_object().at("iv").as_string() == "aXY5");
    CHECK(rows.at(0).as_object().at("key_generation").as_int64() == 2);
    CHECK(rows.at(1).as_object().at("key_generation").as_int64() == 2);
    CHECK(rows.at(2).as_object().at("key_generation").as_int64() == 3);

    // Leaving drops the leaver's wraps and flags the eras stale (the
    // leaver walked away holding the era key). Bob's era stays behind
    // wrapped by him so the history still opens.
    REQUIRE(put_keys(bob, json::object{{"bags", extend_bags}}).result_int() == 200);
    CHECK(!stale_of(alice)); // bob's covered write cleared it
    REQUIRE(send(s.port, http::verb::delete_, "/api/v1/messages/" + cid, bob).result_int() == 204);
    CHECK(stale_of(alice));
    CHECK(stale_of(carol));
    // Alice rotates (extend — history survives for those still here);
    // the flag clears and the leaver's key stops decrypting the future.
    const auto pair_bags =
        json::array{json::object{{"user_id", alice_id}, {"blob", "QQ=="}, {"iv", "MQ=="}},
                    json::object{{"user_id", carol_id}, {"blob", "Qw=="}, {"iv", "Mw=="}}};
    REQUIRE(put_keys(alice, json::object{{"bags", pair_bags}, {"mode", "extend"}}).result_int() ==
            200);
    CHECK(!stale_of(alice));
    CHECK(!stale_of(carol));
    bob_bags =
        json::parse(
            send(s.port, http::verb::get, "/api/v1/conversations/" + cid + "/keys", alice).body())
            .as_array();
    // The rotate kept history (old eras) and bob's era now covers only
    // the members that remain.
    bool saw_bob_era_alice = false;
    for (const auto& bag : bob_bags) {
        if (bag.as_object().at("wrapped_by").as_string() == bob_id) {
            saw_bob_era_alice = true;
            CHECK(bag.as_object().at("wrapped_by_key").as_string() == kSpkiB);
        }
        CHECK(bag.as_object().at("user_id").as_string() != bob_id);
    }
    CHECK(saw_bob_era_alice);
    REQUIRE(send(s.port, http::verb::get, "/api/v1/messages", alice).body().find(cid) !=
            std::string::npos);
    REQUIRE(send(s.port, http::verb::delete_, "/api/v1/messages/" + cid, alice).result_int() ==
            204);
    CHECK(send(s.port, http::verb::get, "/api/v1/messages/" + cid, alice).result_int() == 404);
}

TEST_CASE("native spaces: chat attachments upload, claim and serve") {
    native_env env;
    native_stack& s = env.stack;
    for (const auto& [user, password] :
         std::array{std::pair{"att-a", "attach pass 1"}, std::pair{"att-b", "attach pass 2"}}) {
        REQUIRE(send(s.port, http::verb::post, "/api/v1/auth/register", "",
                     json::serialize(json::object{{"username", user}, {"password", password}}))
                    .result_int() == 201);
    }
    const std::string alice = login_token(s.port, "att-a", "attach pass 1");
    const std::string bob = login_token(s.port, "att-b", "attach pass 2");
    const auto me_id = [&](const std::string& who) {
        return std::string{json::parse(send(s.port, http::verb::get, "/api/v1/me", who).body())
                               .as_object()
                               .at("id")
                               .as_string()};
    };
    const std::string alice_id = me_id(alice);
    const std::string bob_id = me_id(bob);

    // Both sides need chat identities before the conversation can exist.
    REQUIRE(send(s.port, http::verb::put, "/api/v1/chat/identity", alice,
                 json::serialize(json::object{
                     {"public_key", json::string(kSpkiA)}, {"blob", "QQ=="}, {"iv", "MQ=="}}))
                .result_int() == 200);
    REQUIRE(send(s.port, http::verb::put, "/api/v1/chat/identity", bob,
                 json::serialize(json::object{
                     {"public_key", json::string(kSpkiB)}, {"blob", "Qg=="}, {"iv", "Mg=="}}))
                .result_int() == 200);
    const std::string cid = std::string{
        json::parse(send(s.port, http::verb::post, "/api/v1/messages", alice,
                         json::serialize(json::object{{"member_ids", json::array{bob_id}}}))
                        .body())
            .as_object()
            .at("id")
            .as_string()};
    // Sends need a key era to land on.
    REQUIRE(send(s.port, http::verb::put, "/api/v1/conversations/" + cid + "/keys", alice,
                 json::serialize(json::object{
                     {"bags",
                      json::array{
                          json::object{{"user_id", alice_id}, {"blob", "QQ=="}, {"iv", "MQ=="}},
                          json::object{{"user_id", bob_id}, {"blob", "Qg=="}, {"iv", "Mg=="}}}}}))
                .result_int() == 200);

    // Realistic fake ciphertext: 10 payload bytes + 16 tag = 26 decoded bytes.
    const std::string data = "Y2lwaGVydGV4dEFBQUFBQUFBQUFBQUFBQUE=";
    const auto upload = [&](const std::string& who, const std::string& name,
                            const std::string& data_body) {
        return send(
            s.port, http::verb::post, "/api/v1/chat/" + cid + "/attachments", who,
            json::serialize(json::object{
                {"name", name}, {"mime", "text/plain"}, {"iv", "aXYx"}, {"data", data_body}}));
    };

    const auto up = upload(alice, "notes.txt", data);
    REQUIRE(up.result_int() == 201);
    const std::string aid = std::string{json::parse(up.body()).as_object().at("id").as_string()};

    // The send claims the upload and echoes its metadata back.
    const auto sent = send(
        s.port, http::verb::post, "/api/v1/messages/" + cid, alice,
        json::serialize(json::object{
            {"body", "Qm9keQ=="}, {"iv", "aXYy"}, {"key_generation", 0}, {"attachment_id", aid}}));
    REQUIRE(sent.result_int() == 201);
    const auto sent_obj = json::parse(sent.body()).as_object();
    const auto sent_att = sent_obj.at("attachment").as_object();
    CHECK(sent_att.at("id").as_string() == aid);
    CHECK(sent_att.at("name").as_string() == "notes.txt");
    // The size column reports plaintext bytes: decoded length minus the tag.
    CHECK(sent_att.at("size").as_int64() == 10);

    // Members fetch the opaque ciphertext to decrypt with the era key.
    const auto served = send(s.port, http::verb::get, "/api/v1/chat/attachments/" + aid, bob);
    REQUIRE(served.result_int() == 200);
    const auto served_obj = json::parse(served.body()).as_object();
    CHECK(served_obj.at("data").as_string() == data);
    CHECK(served_obj.at("conversation_id").as_string() == cid);

    // Listing carries the attachment for every member.
    const auto listed =
        json::parse(send(s.port, http::verb::get, "/api/v1/messages/" + cid, bob).body());
    REQUIRE(listed.as_array().size() == 1);
    CHECK(listed.as_array().at(0).as_object().at("attachment").as_object().at("id").as_string() ==
          aid);

    // Non-members are blind to the whole thing.
    REQUIRE(
        send(s.port, http::verb::post, "/api/v1/auth/register", "",
             json::serialize(json::object{{"username", "att-c"}, {"password", "attach pass 3"}}))
            .result_int() == 201);
    const std::string carol = login_token(s.port, "att-c", "attach pass 3");
    CHECK(send(s.port, http::verb::get, "/api/v1/chat/attachments/" + aid, carol).result_int() ==
          404);

    // Claims are pinned: wrong sender, wrong conversation, unknown id, and a
    // second claim of the same row all refuse.
    const auto up_bob = upload(bob, "mine.txt", data);
    REQUIRE(up_bob.result_int() == 201);
    const std::string aid_bob =
        std::string{json::parse(up_bob.body()).as_object().at("id").as_string()};
    CHECK(
        send(s.port, http::verb::post, "/api/v1/messages/" + cid, bob,
             json::serialize(json::object{
                 {"body", "Qg=="}, {"iv", "aXYy"}, {"key_generation", 0}, {"attachment_id", aid}}))
            .result_int() == 400);
    CHECK(send(s.port, http::verb::post, "/api/v1/messages/" + cid, alice,
               json::serialize(json::object{{"body", "Qg=="},
                                            {"iv", "aXYy"},
                                            {"key_generation", 0},
                                            {"attachment_id", aid_bob}}))
              .result_int() == 400);
    CHECK(send(s.port, http::verb::post, "/api/v1/messages/" + cid, alice,
               json::serialize(
                   json::object{{"body", "Qg=="},
                                {"iv", "aXYy"},
                                {"key_generation", 0},
                                {"attachment_id", "11111111-2222-3333-4444-555555555555"}}))
              .result_int() == 400);

    // The server caps the encrypted payload (8 MiB plaintext ≈ 12 MiB b64).
    const std::string big(12 * 1024 * 1024 + 16, 'A');
    CHECK(upload(alice, "big.bin", big).result_int() == 413);
}

// The call-signal relay: one sealed envelope, membership-gated, delivered to
// local targets' personal ws channels. The body is opaque to the server.
TEST_CASE("native spaces: call-signal relay rings local members only") {
    native_env env;
    native_stack& s = env.stack;
    for (const auto& [user, password] :
         std::array{std::pair{"csignal-a", "ring pass 1"}, std::pair{"csignal-b", "ring pass 2"},
                    std::pair{"csignal-c", "ring pass 3"}, std::pair{"csignal-d", "ring pass 4"}}) {
        REQUIRE(send(s.port, http::verb::post, "/api/v1/auth/register", "",
                     json::serialize(json::object{{"username", user}, {"password", password}}))
                    .result_int() == 201);
    }
    const auto me_id = [&](const std::string& who) {
        return std::string{json::parse(send(s.port, http::verb::get, "/api/v1/me", who).body())
                               .as_object()
                               .at("id")
                               .as_string()};
    };
    const std::string alice = login_token(s.port, "csignal-a", "ring pass 1");
    const std::string bob = login_token(s.port, "csignal-b", "ring pass 2");
    const std::string alice_id = me_id(alice);
    const std::string bob_id = me_id(bob);
    const std::string carol_id = me_id(login_token(s.port, "csignal-c", "ring pass 3"));
    const std::string dave_id = me_id(login_token(s.port, "csignal-d", "ring pass 4"));

    // Conversation rows go in directly: the relay gates on membership, not on
    // chat identities. Dave is a member with no call-capable client — the
    // delivery report's offline case.
    const auto convo = ether::test::run(env.pool.query(
        "WITH c AS (INSERT INTO conversations (created_by) VALUES ($1::uuid) RETURNING id) "
        "INSERT INTO conversation_members (conversation_id, user_id) "
        "SELECT c.id, m FROM c, unnest(ARRAY[$1::uuid, $2::uuid, $3::uuid]) m "
        "RETURNING conversation_id",
        {alice_id, bob_id, dave_id}));
    REQUIRE(convo.rows.size() >= 1);
    const std::string cid{*convo.rows[0].cells[0]};

    // Bob declares call capability by trading a calls:true ticket, then
    // watches his channels; alice's signal lands as one data frame. The
    // "ready" write guards the subscribe race (see the ws push test in
    // sync_e2e_test.cpp). The stream times out so a missing frame fails the
    // test instead of hanging it.
    const auto ticket_res =
        send(s.port, http::verb::post, "/api/v1/ws-ticket", bob, R"({"calls": true})");
    REQUIRE(ticket_res.result_int() == 200);
    const std::string bob_ticket =
        std::string{json::parse(ticket_res.body()).as_object().at("ticket").as_string()};
    std::string call_frame;
    net::io_context ws_io;
    std::thread watcher([&] {
        try {
            net::ip::tcp::resolver resolver{ws_io};
            beast::tcp_stream stream{ws_io};
            beast::get_lowest_layer(stream).expires_after(std::chrono::seconds{5});
            beast::get_lowest_layer(stream).connect(resolver.resolve("127.0.0.1", s.port));
            beast::websocket::stream<beast::tcp_stream> ws{std::move(stream)};
            ws.handshake("127.0.0.1:" + s.port, "/api/v1/events?ticket=" + bob_ticket);
            ws.write(net::buffer(std::string{"ready"}));
            beast::flat_buffer buffer;
            ws.read(buffer);
            call_frame = beast::buffers_to_string(buffer.data());
        } catch (const std::exception&) {
            call_frame = "error";
        }
    });
    std::this_thread::sleep_for(std::chrono::milliseconds{150});

    // The delivery report: bob's capable socket is watching (delivered), the
    // member without one is named offline — no ring into the void.
    const auto rung =
        send(s.port, http::verb::post, "/api/v1/conversations/" + cid + "/call-signal", alice,
             json::serialize(json::object{
                 {"blob", "c2lnbmFs"}, {"iv", "aXY="}, {"to", json::array{bob_id, dave_id}}}));
    REQUIRE(rung.result_int() == 200);
    const auto report = json::parse(rung.body()).as_object();
    const auto delivered = report.at("delivered").as_array();
    REQUIRE(delivered.size() == 1);
    CHECK(delivered.at(0).as_string() == bob_id);
    const auto offline = report.at("offline").as_array();
    REQUIRE(offline.size() == 1);
    CHECK(offline.at(0).as_string() == dave_id);
    watcher.join();
    REQUIRE(call_frame != "error");
    const auto frame = json::parse(call_frame).as_object().at("call").as_object();
    CHECK(frame.at("cid").as_string() == cid);
    CHECK(frame.at("from").as_string() == alice_id);
    CHECK(frame.at("blob").as_string() == "c2lnbmFs");
    CHECK(frame.at("iv").as_string() == "aXY=");

    // Non-members cannot ring anyone through a cid they merely know.
    CHECK(send(s.port, http::verb::post, "/api/v1/conversations/" + cid + "/call-signal",
               login_token(s.port, "csignal-c", "ring pass 3"),
               json::serialize(
                   json::object{{"blob", "cg=="}, {"iv", "aXY="}, {"to", json::array{bob_id}}}))
              .result_int() == 404);
    // A member cannot ring a non-member either: targets are membership-gated
    // and come back as an empty report, not an error.
    const auto gated =
        send(s.port, http::verb::post, "/api/v1/conversations/" + cid + "/call-signal", alice,
             json::serialize(
                 json::object{{"blob", "cg=="}, {"iv", "aXY="}, {"to", json::array{carol_id}}}));
    REQUIRE(gated.result_int() == 200);
    const auto gated_report = json::parse(gated.body()).as_object();
    CHECK(gated_report.at("delivered").as_array().empty());
    CHECK(gated_report.at("offline").as_array().empty());
    CHECK(
        send(s.port, http::verb::post, "/api/v1/conversations/" + cid + "/call-signal", alice,
             json::serialize(json::object{{"blob", "cg=="}, {"iv", "aXY="}, {"to", json::array{}}}))
            .result_int() == 400);
    const std::string big(6 * 1024 + 16, 'A');
    CHECK(send(s.port, http::verb::post, "/api/v1/conversations/" + cid + "/call-signal", alice,
               json::serialize(
                   json::object{{"blob", big}, {"iv", "aXY="}, {"to", json::array{bob_id}}}))
              .result_int() == 400);
}
