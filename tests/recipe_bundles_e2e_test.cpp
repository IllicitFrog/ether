// Recipe spaces: whole-space bundle export/import, url escaping,
// image-id guards and corrupt-member rejection.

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

namespace zip = ether::sync::zip;

} // namespace

TEST_CASE("native spaces: export and import bundles") {
    native_env env;
    native_stack& s = env.stack;
    std::string& token = env.token;
    const auto created =
        send(s.port, http::verb::post, "/api/v1/spaces", token,
             json::serialize(json::object{{"name", "Bundle Kitchen"}, {"kind", "recipe"}}));
    REQUIRE(created.result_int() == 201);
    const std::string sid =
        std::string{json::parse(created.body()).as_object().at("id").as_string()};
    const auto book = send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/recipe-books",
                           token, json::serialize(json::object{{"name", "Desserts"}}));
    REQUIRE(book.result_int() == 201);
    const std::string book_id =
        std::string{json::parse(book.body()).as_object().at("id").as_string()};
    const std::string png = std::string("\x89PNG\r\n\x1a\n", 8) + "fake-image-payload";
    const std::string webp = std::string("RIFF0000WEBP", 12);
    const auto image =
        send_raw(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/recipe-images", token, png,
                 "image/png");
    REQUIRE(image.result_int() == 201);
    REQUIRE(image.result_int() == 201);
    const std::string image_id =
        std::string{json::parse(image.body()).as_object().at("id").as_string()};

    const auto seed = [&](const std::string& /*title*/, const std::string& body) {
        const auto res =
            send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/recipes", token, body);
        REQUIRE(res.result_int() == 201);
        return std::string{json::parse(res.body()).as_object().at("id").as_string()};
    };
    seed("Pancakes", json::serialize(json::object{{"title", "Pancakes"},
                                                  {"ingredients", json::array{"flour"}},
                                                  {"steps", json::array{"mix"}},
                                                  {"tags", json::array{"breakfast"}},
                                                  {"prep_minutes", 10}}));
    const std::string waffles_id =
        seed("Waffles", json::serialize(json::object{{"title", "Waffles"},
                                                     {"ingredients", json::array{"batter"}},
                                                     {"steps", json::array{"grill"}},
                                                     {"servings", "4"},
                                                     {"cook_minutes", 20},
                                                     {"source_url", "https://example.com/waffles"},
                                                     {"book_ids", json::array{book_id}}}));
    REQUIRE(send(s.port, http::verb::put, "/api/v1/spaces/" + sid + "/recipes/" + waffles_id, token,
                 json::serialize(json::object{
                     {"title", "Waffles"},
                     {"ingredients", json::array{"batter"}},
                     {"steps", json::array{"grill"}},
                     {"servings", "4"},
                     {"cook_minutes", 20},
                     {"source_url", "https://example.com/waffles"},
                     {"book_ids", json::array{book_id}},
                     {"image_urls",
                      json::array{"/api/v1/spaces/" + sid + "/recipe-images/" + image_id}}}))
                .result_int() == 200);

    const auto export_res =
        send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/recipes/export", token);
    REQUIRE(export_res.result_int() == 200);
    CHECK(export_res[http::field::content_type] == "application/zip");
    std::vector<std::byte> exported;
    exported.reserve(export_res.body().size());
    for (const char c : export_res.body()) {
        exported.push_back(static_cast<std::byte>(c));
    }
    auto fetch = [&exported](std::uint64_t offset,
                             std::uint32_t length) -> net::awaitable<std::vector<std::byte>> {
        const std::size_t start = static_cast<std::size_t>(offset);
        const std::size_t end = std::min(start + static_cast<std::size_t>(length), exported.size());
        co_return std::vector<std::byte>(exported.begin() + static_cast<std::ptrdiff_t>(start),
                                         exported.begin() + static_cast<std::ptrdiff_t>(end));
    };
    auto parsed = ether::test::run(zip::reader::parse(std::move(fetch), exported.size()));
    REQUIRE(parsed.has_value());
    const zip::entry* manifest_entry = nullptr;
    bool saw_manifest = false;
    bool saw_pancakes = false;
    for (const auto& e : parsed->entries()) {
        if (e.name == "manifest.json") {
            saw_manifest = true;
            manifest_entry = &e;
        }
        if (e.name.find("pancakes") != std::string::npos) {
            saw_pancakes = true;
        }
    }
    CHECK(saw_manifest);
    CHECK(saw_pancakes);
    const auto manifest_bytes = ether::test::run(parsed->entry_data(*manifest_entry));
    REQUIRE(manifest_bytes.has_value());
    const auto manifest =
        json::parse(std::string{reinterpret_cast<const char*>(manifest_bytes->data()),
                                manifest_bytes->size()})
            .as_object();
    CHECK(manifest.at("format").as_string() == "ether-recipes");
    CHECK(manifest.at("count").as_int64() == 2);
    CHECK(manifest.at("books").as_array().at(0).as_object().at("name").as_string() == "Desserts");
    for (const auto& e : parsed->entries()) {
        if (e.name.find("waffles") != std::string::npos && e.name.ends_with(".json")) {
            const auto wj_bytes = ether::test::run(parsed->entry_data(e));
            REQUIRE(wj_bytes.has_value());
            const auto wj = json::parse(
                std::string{reinterpret_cast<const char*>(wj_bytes->data()), wj_bytes->size()});
            CHECK(wj.as_object().at("cookTime").as_string() == "PT20M");
            CHECK(wj.as_object().at("recipeYield").as_string() == "4");
        }
    }

    // Round-trip into a fresh space: books, images and fields ride along.
    const auto created2 =
        send(s.port, http::verb::post, "/api/v1/spaces", token,
             json::serialize(json::object{{"name", "Bundle Kitchen 2"}, {"kind", "recipe"}}));
    REQUIRE(created2.result_int() == 201);
    const std::string sid2 =
        std::string{json::parse(created2.body()).as_object().at("id").as_string()};
    const auto imported =
        send(s.port, http::verb::post, "/api/v1/spaces/" + sid2 + "/recipes/import", token,
             export_res.body());
    REQUIRE(imported.result_int() == 200);
    const auto report = json::parse(imported.body()).as_object();
    CHECK(report.at("format").as_string() == "ether");
    CHECK(report.at("imported").as_int64() == 2);
    CHECK(report.at("images").as_int64() == 1);
    const auto round_tripped =
        json::parse(
            send(s.port, http::verb::get, "/api/v1/spaces/" + sid2 + "/recipes", token).body())
            .as_array();
    REQUIRE(round_tripped.size() == 2);
    bool waffles_ok = false;
    for (const auto& r : round_tripped) {
        const auto& obj = r.as_object();
        if (obj.at("title").as_string() != "Waffles") {
            continue;
        }
        const auto& minutes = obj.at("cook_minutes");
        CHECK(minutes.is_int64());
        if (minutes.is_int64()) {
            CHECK(minutes.get_int64() == 20);
        }
        CHECK(obj.at("image_urls").as_array().size() == 1);
        waffles_ok = minutes.is_int64() && minutes.get_int64() == 20;
    }
    CHECK(waffles_ok);
    const auto books2 =
        json::parse(
            send(s.port, http::verb::get, "/api/v1/spaces/" + sid2 + "/recipe-books", token).body())
            .as_array();
    REQUIRE(books2.size() == 1);
    CHECK(books2.at(0).as_object().at("recipes").as_int64() == 1);
    // Re-importing skips every title instead of duplicating.
    const auto again = send(s.port, http::verb::post, "/api/v1/spaces/" + sid2 + "/recipes/import",
                            token, export_res.body());
    REQUIRE(again.result_int() == 200);
    CHECK(json::parse(again.body()).as_object().at("imported").as_int64() == 0);
    CHECK(json::parse(again.body()).as_object().at("skipped").as_array().size() == 2);

    // Recipya: <title>/recipe.json + sibling image; the sealed-away image
    // URL pointing at the old server is ignored in favour of the file.
    // Mirrors the real recipya export quirks: accented + Title Case
    // tags, an attribution instead of a URL, servingSize in nutrition.
    const std::string challah_recipe = R"json({
            "@type": "Recipe", "name": "Challah", "cookTime": "PT45M",
            "keywords": "Crème Brûlée, Challah", "recipeCategory": "Side Dish",
            "recipeCuisine": "French",
            "recipeYield": 24, "url": "Janine's Teacher",
            "nutrition": {"calories": "124", "carbohydrateContent": "22",
                          "saturatedFatContent": "3",
                          "servingSize": "24"},
            "image": "http://0.0.0.0:8085/data/images/x.webp",
            "recipeIngredient": ["flour"], "recipeInstructions": [{"text": "braid"}]})json";
    const auto challah_zip =
        make_zip({{"Challah/recipe.json", challah_recipe}, {"Challah/img.webp", webp}});
    const auto challah_res = send(s.port, http::verb::post,
                                  "/api/v1/spaces/" + sid2 + "/recipes/import", token, challah_zip);
    REQUIRE(challah_res.result_int() == 200);
    CHECK(json::parse(challah_res.body()).as_object().at("format").as_string() == "recipya");
    CHECK(json::parse(challah_res.body()).as_object().at("images").as_int64() == 1);
    const auto after_challah =
        json::parse(
            send(s.port, http::verb::get, "/api/v1/spaces/" + sid2 + "/recipes", token).body())
            .as_array();
    for (const auto& r : after_challah) {
        if (r.as_object().at("title").as_string() == "Challah") {
            CHECK(r.as_object().at("cook_minutes").as_int64() == 45);
            CHECK(std::string_view{
                r.as_object().at("image_urls").as_array().at(0).as_string().c_str()}
                      .starts_with("/api/v1/spaces"));
            bool carbs = false;
            bool saturated = false;
            for (const auto& n : r.as_object().at("nutrition").as_array()) {
                // "carbohydrateContent" folds onto the canonical "carbs"
                // label — never the plural dialect the old importer wrote.
                // CamelCase folds too: "saturatedFatContent" lands on
                // "saturated fat", not on a raw "saturatedFat" row.
                const auto label = n.as_object().at("label").as_string();
                if (label == "carbs") {
                    carbs = true;
                }
                if (label == "saturated fat") {
                    saturated = true;
                }
                CHECK(std::string_view{label.c_str()} != "carbohydrates");
                CHECK(std::string_view{label.c_str()} != "saturatedFat");
                CHECK(std::string_view{label.c_str()} != "saturatedFats");
            }
            CHECK(carbs);
            CHECK(saturated);
        }
    }

    // Mealie: slug json + images/<slug>/; display strings for ingredients.
    const std::string mealie_recipe = R"json({
            "name": "Protein Pancakes", "recipeYield": "4 servings",
            "recipeIngredient": [{"display": "2 cups oats"}],
            "recipeInstructions": [{"text": "blend"}],
            "orgURL": "https://example.com/pp", "tags": [{"name": "high-protein"}],
            "nutrition": {"calories": "400"}})json";
    const auto mealie_zip = make_zip(
        {{"pancakes-mealie.json", mealie_recipe}, {"images/pancakes-mealie/original.webp", webp}});
    REQUIRE(send(s.port, http::verb::post, "/api/v1/spaces/" + sid2 + "/recipes/import", token,
                 mealie_zip)
                .result_int() == 200);
    const auto after_mealie =
        json::parse(
            send(s.port, http::verb::get, "/api/v1/spaces/" + sid2 + "/recipes", token).body())
            .as_array();
    for (const auto& r : after_mealie) {
        if (r.as_object().at("title").as_string() == "Protein Pancakes") {
            CHECK(r.as_object().at("source_url").as_string() == "https://example.com/pp");
            CHECK(r.as_object().at("ingredients").as_array().at(0).as_string() == "2 cups oats");
        }
    }

    // Tandoor: YAML exports with nested ingredient maps.
    const std::string tandoor_yaml = "name: Baked Cheesecake\n"
                                     "servings: 12\n"
                                     "working_time: 20\n"
                                     "waiting_time: 60\n"
                                     "source_url: https://example.com/cheesecake\n"
                                     "ingredients:\n"
                                     "  - 200 g flour\n"
                                     "  - amount: 3\n"
                                     "    unit: eggs\n"
                                     "steps:\n"
                                     "  - instruction: bake it\n"
                                     "tags:\n"
                                     "  - Dessert\n"
                                     "nutrition:\n"
                                     "  calories: 300\n"
                                     "image: cheesecake-img.webp\n";
    const auto tandoor_zip =
        make_zip({{"cheesecake.yaml", tandoor_yaml}, {"cheesecake-img.webp", webp}});
    const auto tandoor_res = send(s.port, http::verb::post,
                                  "/api/v1/spaces/" + sid2 + "/recipes/import", token, tandoor_zip);
    REQUIRE(tandoor_res.result_int() == 200);
    CHECK(json::parse(tandoor_res.body()).as_object().at("format").as_string() == "tandoor");
    const auto after_tandoor =
        json::parse(
            send(s.port, http::verb::get, "/api/v1/spaces/" + sid2 + "/recipes", token).body())
            .as_array();
    for (const auto& r : after_tandoor) {
        if (r.as_object().at("title").as_string() == "Baked Cheesecake") {
            CHECK(r.as_object().at("prep_minutes").as_int64() == 20);
            CHECK(r.as_object().at("cook_minutes").as_int64() == 60);
            CHECK(r.as_object().at("ingredients").as_array().at(1).as_string() == "3 eggs");
            CHECK(r.as_object().at("image_urls").as_array().size() == 1);
        }
    }

    // A zip with no recognizable recipe payload is refused, not guessed.
    const auto junk = make_zip({{"hello.txt", "nothing here"}});
    CHECK(send(s.port, http::verb::post, "/api/v1/spaces/" + sid2 + "/recipes/import", token, junk)
              .result_int() == 400);
}

TEST_CASE("native spaces: url escaping, image id guards, corrupt bundle members") {
    native_env env;
    native_stack& s = env.stack;
    std::string& token = env.token;
    const auto created =
        send(s.port, http::verb::post, "/api/v1/spaces", token,
             json::serialize(json::object{{"name", "Edge Kitchen"}, {"kind", "recipe"}}));
    REQUIRE(created.result_int() == 201);
    const std::string sid =
        std::string{json::parse(created.body()).as_object().at("id").as_string()};
    const auto seed = [&](const std::string& body) {
        const auto res =
            send(s.port, http::verb::post, "/api/v1/spaces/" + sid + "/recipes", token, body);
        REQUIRE(res.result_int() == 201);
        return std::string{json::parse(res.body()).as_object().at("id").as_string()};
    };

    // External image links are arbitrary http URLs: commas, quotes and
    // backslashes must survive the text[] literal round-trip intact.
    const std::string spiky = R"(https://imgs.example.com/a,b.jpg?q="x"&r=\y)";
    const std::string spiky_id =
        seed(json::serialize(json::object{{"title", "Spiky Links"},
                                          {"ingredients", json::array{"flour"}},
                                          {"steps", json::array{"mix"}},
                                          {"image_urls", json::array{spiky}}}));
    auto body = json::parse(
        send(s.port, http::verb::get, "/api/v1/spaces/" + sid + "/recipes/" + spiky_id, token)
            .body());
    CHECK(body.as_object().at("image_urls").as_array().size() == 1);
    CHECK(body.as_object().at("image_urls").as_array().at(0).as_string() == spiky);

    // A crafted image path with a non-uuid 36-char suffix stores, updates
    // away and deletes without tripping the uuid cast into a 500.
    const std::string bogus =
        "/api/v1/spaces/" + sid + "/recipe-images/gggg0000-uuuu-iiii-dddd-000000000000";
    const std::string crafted_id =
        seed(json::serialize(json::object{{"title", "Crafted Link"},
                                          {"ingredients", json::array{"flour"}},
                                          {"steps", json::array{"mix"}},
                                          {"image_urls", json::array{bogus}}}));
    CHECK(send(s.port, http::verb::put, "/api/v1/spaces/" + sid + "/recipes/" + crafted_id, token,
               json::serialize(json::object{{"title", "Crafted Link"},
                                            {"ingredients", json::array{"flour"}},
                                            {"steps", json::array{"mix"}}}))
              .result_int() == 200);
    CHECK(send(s.port, http::verb::delete_, "/api/v1/spaces/" + sid + "/recipes/" + spiky_id, token)
              .result_int() == 204);
    CHECK(
        send(s.port, http::verb::delete_, "/api/v1/spaces/" + sid + "/recipes/" + crafted_id, token)
            .result_int() == 204);

    // One corrupt member file fails alone; the rest of the bundle imports.
    const std::string good_recipe = R"json({
            "name": "Still Good", "recipeIngredient": ["flour"],
            "recipeInstructions": [{"text": "bake"}]})json";
    const auto ether_zip =
        make_zip({{"manifest.json", R"({"format": "ether-recipes", "version": 1})"},
                  {"recipes/still-good.json", good_recipe},
                  {"recipes/broken.json", "not json {{{"}});
    const auto ether_res = send(s.port, http::verb::post,
                                "/api/v1/spaces/" + sid + "/recipes/import", token, ether_zip);
    REQUIRE(ether_res.result_int() == 200);
    const auto ether_report = json::parse(ether_res.body()).as_object();
    CHECK(ether_report.at("format").as_string() == "ether");
    CHECK(ether_report.at("imported").as_int64() == 1);
    REQUIRE(ether_report.at("failed").as_array().size() == 1);
    CHECK(ether_report.at("failed").as_array().at(0).as_object().at("title").as_string() ==
          "recipes/broken.json");

    // Same isolation for a corrupt recipya member.
    const auto recipya_zip =
        make_zip({{"Fine Soup/recipe.json", R"json({"name": "Fine Soup"})json"},
                  {"Broken Stew/recipe.json", "{"}});
    const auto recipya_res = send(s.port, http::verb::post,
                                  "/api/v1/spaces/" + sid + "/recipes/import", token, recipya_zip);
    REQUIRE(recipya_res.result_int() == 200);
    const auto recipya_report = json::parse(recipya_res.body()).as_object();
    CHECK(recipya_report.at("imported").as_int64() == 1);
    REQUIRE(recipya_report.at("failed").as_array().size() == 1);
    CHECK(recipya_report.at("failed").as_array().at(0).as_object().at("title").as_string() ==
          "Broken Stew/recipe.json");

    // Third-party exports arrive deflate-compressed (method 8): the
    // reader must inflate members it did not write itself.
    const std::string webp_magic = std::string("RIFF0000WEBP", 12);
    const auto deflated_zip =
        make_zip_mixed({{"Deflated Soup/soup.webp", webp_magic}},
                       {{"Deflated Soup/recipe.json",
                         R"json({"name": "Deflated Soup", "recipeIngredient": ["leek"],
                                     "recipeInstructions": [{"text": "simmer"}]})json"}});
    const auto deflated_res = send(
        s.port, http::verb::post, "/api/v1/spaces/" + sid + "/recipes/import", token, deflated_zip);
    REQUIRE(deflated_res.result_int() == 200);
    const auto deflated_report = json::parse(deflated_res.body()).as_object();
    CHECK(deflated_report.at("format").as_string() == "recipya");
    CHECK(deflated_report.at("imported").as_int64() == 1);
    CHECK(deflated_report.at("images").as_int64() == 1);
}
