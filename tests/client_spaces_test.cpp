// The typed tray client's notes, contacts and people surface — the routes
// the native Notes/Contacts dialogs lean on — against the in-process stack.

#include <algorithm>

#include <boost/json.hpp>
#include <catch2/catch_test_macros.hpp>

#include "native_support.hpp"

#include <ether/client/api.hpp>

namespace {

namespace http = boost::beast::http;
namespace json = boost::json;

using ether::test::login_token;
using ether::test::native_env;
using ether::test::native_stack;
using ether::test::send;

} // namespace

TEST_CASE("native spaces: typed client drives notes, contacts and people") {
    native_env env;
    native_stack& s = env.stack;
    for (const auto& [user, password] : std::array{std::pair{"cspace-a", "pass phrase one"},
                                                   std::pair{"cspace-b", "pass phrase two"}}) {
        REQUIRE(send(s.port, http::verb::post, "/api/v1/auth/register", "",
                     json::serialize(json::object{{"username", user}, {"password", password}}))
                    .result_int() == 201);
    }
    ether::client::api_client alice{"127.0.0.1", s.port, /*tls=*/false, /*verify=*/false};
    alice.login("cspace-a", "pass phrase one");
    const std::string alice_token = login_token(s.port, "cspace-a", "pass phrase one");

    const auto people = alice.chat_people();
    // The merged directory: locals except self, handle and key flag attached.
    // native_env seeds "ana", so two locals besides alice are in there.
    const auto ours = std::find_if(people.begin(), people.end(), [](const auto& person) {
        return person.username == "cspace-b";
    });
    REQUIRE(ours != people.end());
    CHECK(ours->handle == "cspace-b");
    CHECK(ours->domain.empty());
    CHECK_FALSE(ours->has_chat_key);
    const std::string bob_id = ours->id;

    SECTION("contacts round-trip through the typed client") {
        const auto space = alice.create_space("People", "contacts");
        ether::client::contact_input in;
        in.name = "Ada Lovelace";
        in.organization = "Analytical Engine Ltd";
        in.emails = {"ada@example.test"};
        in.phones = {"+1 555 0100"};
        in.address = "12 St James's";
        in.birthday = "1815-12-10";
        in.notes = "first programmer";
        const auto created = alice.create_contact(space.id, in);
        CHECK(created.can_edit);
        CHECK(created.can_delete);
        CHECK_FALSE(created.linked.has_value());

        // The server-side q filter drives the search box.
        REQUIRE(alice.list_contacts(space.id, "ada").size() == 1);
        CHECK(alice.list_contacts(space.id, "nobody").empty());

        // Linking takes the person's id from the directory.
        in.linked_user_id = bob_id;
        const auto updated = alice.update_contact(space.id, created.id, in);
        REQUIRE(updated.linked.has_value());
        CHECK(updated.linked->username == "cspace-b");
        CHECK(updated.linked->handle == "cspace-b");

        auto listed = alice.list_contacts(space.id, "");
        REQUIRE(listed.size() == 1);
        REQUIRE(listed[0].linked.has_value());
        CHECK(listed[0].linked->id == bob_id);

        alice.delete_contact(space.id, created.id);
        CHECK(alice.list_contacts(space.id, "").empty());

        // A shared contacts space shows up in bob's shared-with-me and the
        // dialogs' selector: editor role, owner attributed, fully usable.
        REQUIRE(send(s.port, http::verb::post, "/api/v1/grants", alice_token,
                     json::serialize(json::object{
                         {"space_id", space.id}, {"user_id", bob_id}, {"role", "editor"}}))
                    .result_int() == 201);
        ether::client::api_client bob{"127.0.0.1", s.port, /*tls=*/false, /*verify=*/false};
        bob.login("cspace-b", "pass phrase two");
        const auto shared = bob.shared_with_me();
        REQUIRE(shared.size() == 1);
        CHECK(shared[0].space_id == space.id);
        CHECK(shared[0].space_kind == "contacts");
        CHECK(shared[0].role == "editor");
        CHECK(shared[0].owner_username == "cspace-a");
        REQUIRE_FALSE(shared[0].grant_id.empty());
        CHECK_FALSE(shared[0].node_id.has_value());
        CHECK(bob.create_contact(space.id, in).can_edit);
    }

    SECTION("notes quick-add appends an attributed line") {
        const auto space = alice.create_space("Scratch", "notes");
        // The tray only reads and quick-adds, so the seed card goes in raw.
        const auto made =
            send(s.port, http::verb::post, "/api/v1/spaces/" + space.id + "/notes", alice_token,
                 json::serialize(json::object{{"title", "Ideas"}, {"body", "first line"}}));
        REQUIRE(made.result_int() == 201);

        const auto cards = alice.list_notes(space.id);
        REQUIRE(cards.size() == 1);
        REQUIRE(cards[0].lines.size() == 1);
        CHECK(cards[0].lines[0].text == "first line");
        CHECK(cards[0].lines[0].author == "cspace-a");
        CHECK(cards[0].can_edit);
        CHECK_FALSE(cards[0].pinned);
        CHECK(cards[0].title == "Ideas");

        // The composer's commit: whole-card PATCH, the server diffs lines.
        std::string body;
        for (const auto& line : cards[0].lines) {
            body += line.text;
            body += '\n';
        }
        body += "second line";
        const auto updated = alice.update_note(space.id, cards[0].id, cards[0].title, body);
        REQUIRE(updated.lines.size() == 2);
        CHECK(updated.lines[0].text == "first line");
        CHECK(updated.lines[0].author == "cspace-a");
        CHECK(updated.lines[1].text == "second line");
        CHECK(updated.lines[1].author == "cspace-a");
        REQUIRE(updated.edited_by.has_value());
        CHECK(*updated.edited_by == "cspace-a");

        // A fresh list reflects the update (order, edited_by, line authorship).
        const auto reread = alice.list_notes(space.id);
        REQUIRE(reread.size() == 1);
        REQUIRE(reread[0].lines.size() == 2);

        // A viewer-role share lists the space in shared-with-me and the
        // cards come back read-only — the composer hides in the tray.
        REQUIRE(send(s.port, http::verb::post, "/api/v1/grants", alice_token,
                     json::serialize(json::object{
                         {"space_id", space.id}, {"user_id", bob_id}, {"role", "viewer"}}))
                    .result_int() == 201);
        ether::client::api_client bob{"127.0.0.1", s.port, /*tls=*/false, /*verify=*/false};
        bob.login("cspace-b", "pass phrase two");
        const auto shared = bob.shared_with_me();
        REQUIRE(shared.size() == 1);
        CHECK(shared[0].space_kind == "notes");
        CHECK(shared[0].role == "viewer");
        const auto bob_cards = bob.list_notes(space.id);
        REQUIRE(bob_cards.size() == 1);
        CHECK_FALSE(bob_cards[0].can_edit);
    }
}
