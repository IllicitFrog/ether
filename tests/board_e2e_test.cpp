// Board spaces: threads, markdown replies and moderation rules.

#include <boost/json.hpp>
#include <catch2/catch_test_macros.hpp>

#include "native_support.hpp"

namespace {

namespace beast = boost::beast;
namespace http = beast::http;
namespace net = boost::asio;
namespace json = boost::json;

using ether::test::body_request;
using ether::test::body_response;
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

TEST_CASE("native spaces: threads, markdown replies and delete rules") {
    native_env env;
    auto& pool = env.pool;
    native_stack& s = env.stack;
    std::string& token = env.token;
    const auto created = send(s.port, http::verb::post, "/api/v1/spaces", token,
                              json::serialize(json::object{{"name", "Talk"}, {"kind", "board"}}));
    REQUIRE(created.result_int() == 201);
    const std::string sid =
        std::string{json::parse(created.body()).as_object().at("id").as_string()};

    // Threads need a title; bodies carry rich HTML verbatim.
    CHECK(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/posts", token,
               json::serialize(json::object{{"body", "no title"}}))
              .result_int() == 400);
    const auto thread =
        send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/posts", token,
             json::serialize(json::object{
                 {"title", "Release plan"},
                 {"body", "<p><b>bold</b> plan with <code>code</code></p><ul><li>one</li></ul>"}}));
    REQUIRE(thread.result_int() == 201);
    const auto thread_obj = json::parse(thread.body()).as_object();
    CHECK(thread_obj.at("body").as_string().find("<b>bold</b>") != std::string::npos);
    const std::string tid = std::string{thread_obj.at("id").as_string()};

    // A second user with a viewer grant can read but not post.
    REQUIRE(send(s.port, http::verb::post, "/api/v1/auth/register", "",
                 json::serialize(json::object{{"username", "ivy"}, {"password", "native pass 2"}}))
                .result_int() == 201);
    const std::string ivy = login_token(s.port, "ivy", "native pass 2");
    REQUIRE(!ivy.empty());
    REQUIRE(send(s.port, http::verb::post, "/api/v1/grants", token,
                 json::serialize(json::object{{"space_id", sid},
                                              {"principal_type", "user"},
                                              {"principal", "ivy"},
                                              {"role", "viewer"}}))
                .result_int() == 201);
    CHECK(send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/posts", ivy).result_int() ==
          200);
    CHECK(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/posts", ivy,
               json::serialize(json::object{{"title", "x"}, {"body", "y"}}))
              .result_int() == 403);

    // Promoted to editor: replies attach to threads, not to replies.
    ether::test::run(pool.exec("UPDATE grants SET role = 'editor' WHERE principal_id = "
                               "(SELECT id FROM users WHERE username = 'ivy')"));
    REQUIRE(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/posts", ivy,
                 json::serialize(json::object{
                     {"body", "<blockquote>quoting <b>you</b></blockquote>"}, {"parent_id", tid}}))
                .result_int() == 201);
    CHECK(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/posts", ivy,
               json::serialize(json::object{{"body", "bad"},
                                            {"parent_id", "00000000-0000-0000-0000-000000000000"}}))
              .result_int() == 400);

    const auto listed = send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/posts", token);
    REQUIRE(listed.result_int() == 200);
    const auto rows = json::parse(listed.body()).as_array();
    REQUIRE(rows.size() == 2);
    int replies = 0;
    for (const auto& row : rows) {
        CHECK(row.as_object().at("can_delete").as_bool());
        if (row.as_object().at("parent_id").is_string()) {
            ++replies;
            CHECK(row.as_object().at("author").as_string() == "ivy");
        }
    }
    CHECK(replies == 1);

    // Board notifications are per-space and default off: ivy saw nothing
    // from the first thread; enabling the space delivers the next one.
    {
        const auto board_notes = [&](const std::string& who) {
            int seen = 0;
            for (const auto& note :
                 json::parse(send(s.port, http::verb::get, "/api/v1/notifications", who).body())
                     .as_array()) {
                if (note.as_object().at("kind").as_string() == "board") {
                    seen += 1;
                }
            }
            return seen;
        };
        CHECK(board_notes(ivy) == 0);
        REQUIRE(send(s.port, http::verb::put, "/api/v1/notifications/prefs", ivy,
                     json::serialize(json::object{{"space_id", sid}, {"enabled", true}}))
                    .result_int() == 200);
        const auto second =
            send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/posts", token,
                 json::serialize(
                     json::object{{"title", "Second thread"}, {"body", "<p>more news</p>"}}));
        REQUIRE(second.result_int() == 201);
        CHECK(board_notes(ivy) == 1);
        // The extra thread goes away so the later empty-listing check holds.
        const std::string second_id =
            std::string{json::parse(second.body()).as_object().at("id").as_string()};
        REQUIRE(send(s.port, http::verb::delete_, "/api/v1/spaces/" + sid + "/posts/" + second_id,
                     token)
                    .result_int() == 204);
    }

    const auto ivy_listed = send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/posts", ivy);
    REQUIRE(ivy_listed.result_int() == 200);
    for (const auto& row : json::parse(ivy_listed.body()).as_array()) {
        const auto& obj = row.as_object();
        CHECK(obj.at("can_delete").as_bool() == (obj.at("author").as_string() == "ivy"));
        CHECK(obj.at("can_edit").as_bool() == (obj.at("author").as_string() == "ivy"));
    }

    // Editing is the author's alone: even the space owner may not rewrite
    // someone else's words; the author's edit stamps edited_at.
    std::string reply_id;
    for (const auto& row :
         json::parse(
             send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/posts", token).body())
             .as_array()) {
        const auto& obj = row.as_object();
        if (obj.at("parent_id").is_string()) {
            reply_id = std::string{obj.at("id").as_string()};
        }
    }
    const auto patched =
        send(s.port, http::verb::patch, "/api/v1/spaces/" + sid + "/posts/" + reply_id, ivy,
             json::serialize(json::object{{"body", "<p>quoting <b>you</b>, amended</p>"}}));
    REQUIRE(patched.result_int() == 200);
    const auto patched_obj = json::parse(patched.body()).as_object();
    CHECK(patched_obj.at("body").as_string().find("amended") != std::string::npos);
    CHECK(patched_obj.at("edited_at").is_string());
    CHECK(send(s.port, http::verb::patch, "/api/v1/spaces/" + sid + "/posts/" + reply_id, token,
               json::serialize(json::object{{"body", "<p>hijacked</p>"}}))
              .result_int() == 403);
    CHECK(send(s.port, http::verb::patch,
               "/api/v1/spaces/" + sid + "/posts/00000000-0000-0000-0000-000000000000", ivy,
               json::serialize(json::object{{"body", "<p>x</p>"}}))
              .result_int() == 404);

    // Pinning is the board owner's privilege: a member cannot pin, a
    // reply cannot carry a pin, a pinned thread floats above older
    // threads, and unpinning restores the ordinary order.
    const auto pin_state = [&](const std::string& who) {
        bool any_pinned = false;
        for (const auto& row :
             json::parse(
                 send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/posts", who).body())
                 .as_array()) {
            if (row.as_object().at("pinned_at").is_string()) {
                any_pinned = true;
            }
        }
        return any_pinned;
    };
    CHECK(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/posts/" + reply_id + "/pin",
               token, json::serialize(json::object{{"pinned", true}}))
              .result_int() == 400);
    CHECK(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/posts/" + tid + "/pin", ivy,
               json::serialize(json::object{{"pinned", true}}))
              .result_int() == 403);
    const auto third =
        send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/posts", token,
             json::serialize(json::object{{"title", "Pinned notice"}, {"body", "<p>read me</p>"}}));
    REQUIRE(third.result_int() == 201);
    const std::string third_id =
        std::string{json::parse(third.body()).as_object().at("id").as_string()};
    CHECK(pin_state(token) == false);
    REQUIRE(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/posts/" + third_id + "/pin",
                 token, json::serialize(json::object{{"pinned", true}}))
                .result_int() == 200);
    CHECK(pin_state(token) == true);
    {
        const auto list_now = json::parse(
            send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/posts", token).body());
        bool first_thread = true;
        for (const auto& row : list_now.as_array()) {
            const auto& obj = row.as_object();
            CHECK(obj.at("can_pin").as_bool() == (obj.at("author").as_string() != "ivy"));
            if (!obj.at("parent_id").is_string()) {
                CHECK(first_thread == (obj.at("id").as_string() == third_id));
                first_thread = false;
            }
        }
    }
    REQUIRE(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/posts/" + third_id + "/pin",
                 token, json::serialize(json::object{{"pinned", false}}))
                .result_int() == 200);
    CHECK(pin_state(token) == false);
    // Cleanup keeps the later empty-listing checks intact.
    REQUIRE(send(s.port, http::verb::delete_, "/api/v1/spaces/" + sid + "/posts/" + third_id, token)
                .result_int() == 204);

    // Categories: two levels (category → sub, never deeper), managed by
    // the board's owner alone; members only file threads into them.
    CHECK(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/board-categories", ivy,
               json::serialize(json::object{{"name", "Ivy's"}}))
              .result_int() == 403);
    REQUIRE(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/board-categories", token,
                 json::serialize(json::object{{"name", "Projects"}}))
                .result_int() == 201);
    const auto cats_now = json::parse(send(s.port, http::verb::get,
                                           "/api/v1/spaces/" + sid + "/board-categories", token)
                                          .body())
                              .as_object();
    REQUIRE(cats_now.at("categories").as_array().size() == 1);
    CHECK(cats_now.at("can_manage").as_bool() == true);
    const std::string projects_id =
        std::string{cats_now.at("categories").as_array().at(0).as_object().at("id").as_string()};
    CHECK(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/board-categories", token,
               json::serialize(json::object{{"name", ""}}))
              .result_int() == 400);
    REQUIRE(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/board-categories", token,
                 json::serialize(json::object{{"name", "Garden"}, {"parent_id", projects_id}}))
                .result_int() == 201);
    std::string garden_id;
    {
        const auto listed_cats = json::parse(
            send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/board-categories", ivy)
                .body());
        const auto& list = listed_cats.as_object().at("categories").as_array();
        REQUIRE(list.size() == 2);
        CHECK(listed_cats.as_object().at("can_manage").as_bool() == false);
        for (const auto& cat : list) {
            const auto& obj = cat.as_object();
            if (obj.at("name").as_string() == "Garden") {
                garden_id = std::string{obj.at("id").as_string()};
                CHECK(obj.at("parent_id").as_string() == projects_id);
            }
        }
        REQUIRE(!garden_id.empty());
    }
    // A sub of a sub is refused: the tree stops at two levels.
    CHECK(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/board-categories", token,
               json::serialize(json::object{{"name", "Beds"}, {"parent_id", garden_id}}))
              .result_int() == 400);
    // Renaming is the owner's privilege too; the new name flows through
    // every listing.
    CHECK(send(s.port, http::verb::patch,
               "/api/v1/spaces/" + sid + "/board-categories/" + projects_id, ivy,
               json::serialize(json::object{{"name", "Hidden"}}))
              .result_int() == 403);
    CHECK(send(s.port, http::verb::patch,
               "/api/v1/spaces/" + sid + "/board-categories/" + projects_id, token,
               json::serialize(json::object{{"name", ""}}))
              .result_int() == 400);
    CHECK(send(s.port, http::verb::patch,
               "/api/v1/spaces/" + sid + "/board-categories/00000000-0000-0000-0000-000000000000",
               token, json::serialize(json::object{{"name", "Nope"}}))
              .result_int() == 404);
    REQUIRE(send(s.port, http::verb::patch,
                 "/api/v1/spaces/" + sid + "/board-categories/" + projects_id, token,
                 json::serialize(json::object{{"name", "Work"}}))
                .result_int() == 200);
    {
        bool renamed = false;
        for (const auto& cat :
             json::parse(
                 send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/board-categories", token)
                     .body())
                 .as_object()
                 .at("categories")
                 .as_array()) {
            if (cat.as_object().at("id").as_string() == projects_id) {
                renamed = cat.as_object().at("name").as_string() == "Work";
            }
        }
        CHECK(renamed);
    }
    // The uncategorized tab is a renameable label, not a category row:
    // 'General' until the owner renames it, and members cannot.
    {
        const auto cats_envelope = json::parse(
            send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/board-categories", token)
                .body());
        CHECK(cats_envelope.as_object().at("general_label").as_string() == "General");
        CHECK(send(s.port, http::verb::patch, "/api/v1/spaces/" + sid + "/board-general", ivy,
                   json::serialize(json::object{{"name", "Lounge"}}))
                  .result_int() == 403);
        CHECK(send(s.port, http::verb::patch, "/api/v1/spaces/" + sid + "/board-general", token,
                   json::serialize(json::object{{"name", ""}}))
                  .result_int() == 400);
        REQUIRE(send(s.port, http::verb::patch, "/api/v1/spaces/" + sid + "/board-general", token,
                     json::serialize(json::object{{"name", "Hangout"}}))
                    .result_int() == 200);
        const auto relisted = json::parse(
            send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/board-categories", token)
                .body());
        CHECK(relisted.as_object().at("general_label").as_string() == "Hangout");
    }
    // Threads file into either level; replies never carry a category, and
    // the category must belong to this space.
    const auto garden_thread = send(
        s.port, http::verb::post, "/api/v1/spaces/" + sid + "/posts", token,
        json::serialize(json::object{
            {"title", "Garden update"}, {"body", "<p>tomatoes</p>"}, {"category_id", garden_id}}));
    REQUIRE(garden_thread.result_int() == 201);
    CHECK(json::parse(garden_thread.body()).as_object().at("category_id").as_string() == garden_id);
    const std::string garden_tid =
        std::string{json::parse(garden_thread.body()).as_object().at("id").as_string()};
    CHECK(
        send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/posts", token,
             json::serialize(json::object{{"title", "Bad"},
                                          {"body", "<p>x</p>"},
                                          {"category_id", "00000000-0000-0000-0000-000000000000"}}))
            .result_int() == 400);
    CHECK(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/posts", ivy,
               json::serialize(json::object{
                   {"body", "<p>re</p>"}, {"parent_id", garden_tid}, {"category_id", garden_id}}))
              .result_int() == 400);
    {
        const auto counts = json::parse(
            send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/board-categories", token)
                .body());
        for (const auto& cat : counts.as_object().at("categories").as_array()) {
            const auto& obj = cat.as_object();
            CHECK(obj.at("thread_count").as_int64() ==
                  (obj.at("name").as_string() == "Garden" ? 1 : 0));
        }
    }
    // Moving threads between categories is the owner's privilege.
    CHECK(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/posts/" + tid + "/category",
               ivy, json::serialize(json::object{{"category_id", projects_id}}))
              .result_int() == 403);
    REQUIRE(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/posts/" + tid + "/category",
                 token, json::serialize(json::object{{"category_id", projects_id}}))
                .result_int() == 200);
    {
        const auto counts = json::parse(
            send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/board-categories", token)
                .body());
        for (const auto& cat : counts.as_object().at("categories").as_array()) {
            const auto& obj = cat.as_object();
            CHECK(obj.at("thread_count").as_int64() == 1);
        }
    }
    // Deleting the parent cascades its sub; filed threads go back to
    // General (category_id null).
    REQUIRE(send(s.port, http::verb::delete_,
                 "/api/v1/spaces/" + sid + "/board-categories/" + projects_id, token)
                .result_int() == 204);
    {
        const auto after = json::parse(
            send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/board-categories", token)
                .body());
        CHECK(after.as_object().at("categories").as_array().empty());
        bool garden_general = false;
        for (const auto& row :
             json::parse(
                 send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/posts", token).body())
                 .as_array()) {
            if (row.as_object().at("id").as_string() == garden_tid) {
                garden_general = !row.as_object().at("category_id").is_string();
            }
        }
        CHECK(garden_general);
    }
    REQUIRE(
        send(s.port, http::verb::delete_, "/api/v1/spaces/" + sid + "/posts/" + garden_tid, token)
            .result_int() == 204);

    // Locks: the thread's author or the board's owner freezes discussion —
    // no new replies from anyone (the locker included), while authors keep
    // editing their own posts.
    REQUIRE(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/posts", ivy,
                 json::serialize(json::object{{"title", "Ivy's log"}, {"body", "<p>day one</p>"}}))
                .result_int() == 201);
    std::string ivy_log;
    for (const auto& row :
         json::parse(
             send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/posts", token).body())
             .as_array()) {
        const auto& obj = row.as_object();
        if (obj.at("title").as_string() == "Ivy's log") {
            ivy_log = std::string{obj.at("id").as_string()};
            CHECK(obj.at("can_lock").as_bool() == true); // owner sees it too
        }
        if (obj.at("parent_id").is_string()) {
            CHECK(obj.at("can_lock").as_bool() == false); // replies never
            CHECK(obj.at("can_move").as_bool() == false);
        }
    }
    // The same thread from the author's side: she may lock it, but cannot
    // move it — recategorizing belongs to the board's owner.
    for (const auto& row :
         json::parse(send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/posts", ivy).body())
             .as_array()) {
        const auto& obj = row.as_object();
        if (obj.at("id").as_string() == ivy_log) {
            CHECK(obj.at("can_lock").as_bool() == true);
            CHECK(obj.at("can_move").as_bool() == false);
        }
        if (obj.at("parent_id").is_null() && obj.at("author").as_string() != "ivy") {
            CHECK(obj.at("can_lock").as_bool() == false); // not her thread
        }
    }
    REQUIRE(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/posts/" + ivy_log + "/lock",
                 ivy, json::serialize(json::object{{"locked", true}}))
                .result_int() == 200);
    // The author cannot reply to their own locked thread either.
    CHECK(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/posts", ivy,
               json::serialize(json::object{{"body", "<p>still mine</p>"}, {"parent_id", ivy_log}}))
              .result_int() == 403);
    CHECK(
        send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/posts", token,
             json::serialize(json::object{{"body", "<p>owner reply</p>"}, {"parent_id", ivy_log}}))
            .result_int() == 403);
    // Author edits survive the lock: the lock freezes discussion, not the
    // authors' words.
    REQUIRE(send(s.port, http::verb::patch, "/api/v1/spaces/" + sid + "/posts/" + ivy_log, ivy,
                 json::serialize(json::object{{"body", "<p>day one, amended</p>"}}))
                .result_int() == 200);
    // Neither author-nor-owner may lock someone else's thread.
    CHECK(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/posts/" + tid + "/lock", ivy,
               json::serialize(json::object{{"locked", true}}))
              .result_int() == 403);
    // The owner's unlock overrides the author's lock; replies return.
    REQUIRE(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/posts/" + ivy_log + "/lock",
                 token, json::serialize(json::object{{"locked", false}}))
                .result_int() == 200);
    REQUIRE(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/posts", ivy,
                 json::serialize(json::object{{"body", "<p>day two</p>"}, {"parent_id", ivy_log}}))
                .result_int() == 201);
    // And a locked thread still deletes: the owner re-locks, then cleans
    // up so the later empty-listing checks hold.
    REQUIRE(send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/posts/" + ivy_log + "/lock",
                 token, json::serialize(json::object{{"locked", true}}))
                .result_int() == 200);
    CHECK(send(s.port, http::verb::delete_, "/api/v1/spaces/" + sid + "/posts/" + ivy_log, token)
              .result_int() == 204);

    // Authors may delete their own posts; non-authors may not. The space
    // owner can delete anything (thread deletion cascades to replies).
    // ivy did not author the thread and is not the owner/admin.
    CHECK(send(s.port, http::verb::delete_, "/api/v1/spaces/" + sid + "/posts/" + tid, ivy)
              .result_int() == 404);
    // ivy authored the reply: author delete works.
    CHECK(send(s.port, http::verb::delete_, "/api/v1/spaces/" + sid + "/posts/" + reply_id, ivy)
              .result_int() == 204);
    CHECK(send(s.port, http::verb::delete_, "/api/v1/spaces/" + sid + "/posts/" + tid, token)
              .result_int() == 204);
    CHECK(
        json::parse(send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/posts", token).body())
            .as_array()
            .empty());
}
