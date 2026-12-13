// parse_recipe_json_ld fixtures: the JSON-LD spellings real recipe sites emit.

#include <catch2/catch_test_macros.hpp>

#include <ether/sync/scraper.hpp>

#include <string>

namespace {

std::string page(const std::string& ld) {
    return "<!doctype html><html><head><script type=\"application/ld+json\">" + ld +
           "</script></head><body>x</body></html>";
}

} // namespace

using ether::sync::parse_recipe_json_ld;

TEST_CASE("scraper reads ImageObject pictures, nutrition and steps") {
    const auto scraped = parse_recipe_json_ld(page(R"({
        "@context": "https://schema.org",
        "@type": "Recipe",
        "name": "Apple Pie",
        "description": "a long personal story nobody wants",
        "recipeIngredient": ["6 apples", "1 cup sugar"],
        "recipeInstructions": [
            {"@type": "HowToStep", "text": "Peel"},
            {"@type": "HowToStep", "text": "Bake"}
        ],
        "recipeYield": "8 servings",
        "image": [
            {"@type": "ImageObject", "url": "https://cdn.example.com/hero.jpg"},
            {"@type": "ImageObject", "contentUrl": "https://cdn.example.com/slice.jpg"},
            "https://cdn.example.com/crust.jpg",
            {"@type": "ImageObject", "url": "https://cdn.example.com/hero.jpg"}
        ],
        "prepTime": "PT30M",
        "cookTime": "PT1H15M",
        "keywords": "dessert, pie",
        "nutrition": {
            "@type": "NutritionInformation",
            "calories": "320 kcal",
            "proteinContent": "3 g",
            "fatContent": "14 g",
            "carbohydrateContent": "47 g"
        }
    })"));

    REQUIRE(scraped.found);
    CHECK(scraped.title == "Apple Pie");
    CHECK(scraped.ingredients == std::vector<std::string>{"6 apples", "1 cup sugar"});
    CHECK(scraped.steps == std::vector<std::string>{"Peel", "Bake"});
    CHECK(scraped.servings == "8 servings");
    CHECK(scraped.prep_minutes == 30);
    CHECK(scraped.cook_minutes == 75);
    // The story is deliberately not scraped (no description field exists).
    // ImageObject url/contentUrl spellings resolve; duplicates collapse.
    CHECK(scraped.image_urls == std::vector<std::string>{"https://cdn.example.com/hero.jpg",
                                                         "https://cdn.example.com/slice.jpg",
                                                         "https://cdn.example.com/crust.jpg"});
    REQUIRE(scraped.nutrition.size() == 4);
    CHECK(scraped.nutrition[0].first == "calories");
    CHECK(scraped.nutrition[0].second == "320 kcal");
    CHECK(scraped.nutrition[1].first == "protein");
    CHECK(scraped.nutrition[3].first == "carbs");
}

TEST_CASE("scraper handles a lone ImageObject and @graph nesting") {
    const auto scraped = parse_recipe_json_ld(page(R"({
        "@context": "https://schema.org",
        "@graph": [{
            "@type": "Recipe",
            "name": "Soup",
            "recipeIngredient": ["broth"],
            "recipeInstructions": "Simmer for a while",
            "image": {"@type": "ImageObject", "url": "https://cdn.example.com/soup.jpg"}
        }]
    })"));

    REQUIRE(scraped.found);
    CHECK(scraped.title == "Soup");
    CHECK(scraped.steps == std::vector<std::string>{"Simmer for a while"});
    CHECK(scraped.image_urls == std::vector<std::string>{"https://cdn.example.com/soup.jpg"});
    CHECK(scraped.nutrition.empty());
}

TEST_CASE("scraper caps the slideshow and skips non-http pictures") {
    std::string urls;
    for (int i = 0; i < 12; i++) {
        urls += (i > 0 ? std::string{","} : std::string{}) + "\"https://cdn.example.com/p" +
                std::to_string(i) + ".jpg\"";
    }
    const auto scraped =
        parse_recipe_json_ld(page(R"({"@type":"Recipe","name":"Many","recipeIngredient":["x"],)"
                                  R"("recipeInstructions":["y"],)"
                                  "\"image\":[" +
                                  urls + R"(,"/relative/path.jpg","//protocol.relative.jpg"]})"));

    REQUIRE(scraped.found);
    CHECK(scraped.image_urls.size() == 8);
    CHECK(scraped.image_urls.front() == "https://cdn.example.com/p0.jpg");
    CHECK(scraped.image_urls.back() == "https://cdn.example.com/p7.jpg");
}

TEST_CASE("scraper decodes HTML entities in scraped text") {
    const auto scraped = parse_recipe_json_ld(page(R"({
        "@type": "Recipe",
        "name": "Chef John&#39;s Sourdough Bread",
        "recipeIngredient": ["50 &#8211; 100 g starter&nbsp;",
                             "flour &amp; water &#x2661;"],
        "recipeInstructions": ["Knead &mdash; gently"],
        "recipeYield": "&nbsp;8&nbsp;"
    })"));

    REQUIRE(scraped.found);
    CHECK(scraped.title == "Chef John's Sourdough Bread");
    // Numeric entities become their UTF-8 characters (&#8211; = en dash);
    // &nbsp; becomes a plain space; edges are trimmed.
    CHECK(scraped.ingredients[0] == "50 \u2013 100 g starter");
    CHECK(scraped.ingredients[1] == "flour & water \u2661");
    CHECK(scraped.steps[0] == "Knead &mdash; gently");
    CHECK(scraped.servings == "8");
}

TEST_CASE("scraper falls back to thumbnailUrl and og:image meta tags") {
    const auto by_thumb = parse_recipe_json_ld(page(
        R"({"@type":"Recipe","name":"A","recipeIngredient":["x"],)"
        R"("recipeInstructions":["y"],"thumbnailUrl":{"@type":"ImageObject","url":"https://cdn.example.com/t.jpg"}})"));
    CHECK(by_thumb.found);
    CHECK(by_thumb.image_urls == std::vector<std::string>{"https://cdn.example.com/t.jpg"});

    const std::string with_meta =
        "<html><head>"
        "<meta property=\"og:image\" content=\"https://cdn.example.com/og.jpg\">"
        "<meta name=\"twitter:image\" content=\"https://cdn.example.com/tw.jpg\">"
        "<meta property=\"og:image\" content=\"https://cdn.example.com/og.jpg\">"
        "</head><body><script type=\"application/ld+json\">"
        R"({"@type":"Recipe","name":"B","recipeIngredient":["x"],"recipeInstructions":["y"]})"
        "</script></body></html>";
    const auto by_meta = parse_recipe_json_ld(with_meta);
    REQUIRE(by_meta.found);
    CHECK(by_meta.image_urls == std::vector<std::string>{"https://cdn.example.com/og.jpg",
                                                         "https://cdn.example.com/tw.jpg"});
}

TEST_CASE("scraper reports nothing for pages without a recipe") {
    const auto scraped = parse_recipe_json_ld(page(R"({"@type":"WebPage","name":"nope"})"));
    CHECK(!scraped.found);
    CHECK(!scraped.error.empty());
}

TEST_CASE("scraper connects IPv4 first and refuses private addresses") {
    using ether::sync::connect_order;
    using ether::sync::net::ip::make_address;
    using ether::sync::net::ip::tcp;

    const tcp::endpoint v6a{make_address("2606:4700::6812:7ac"), 443};
    const tcp::endpoint v6b{make_address("2606:4700::6812:6ac"), 443};
    const tcp::endpoint v4a{make_address("104.18.7.172"), 443};
    const tcp::endpoint v4b{make_address("104.18.6.172"), 443};

    // DNS hands an IPv6-enabled host the AAAA records first; a dead IPv6
    // route would sit on the first one until the whole time budget is gone.
    const auto ordered = connect_order({v6a, v6b, v4a, v4b});
    REQUIRE(ordered.has_value());
    CHECK(*ordered == std::vector<tcp::endpoint>{v4a, v4b, v6a, v6b});

    // IPv6-only hosts are untouched: order within a family is kept.
    const auto v6_only = connect_order({v6b, v6a});
    REQUIRE(v6_only.has_value());
    CHECK(*v6_only == std::vector<tcp::endpoint>{v6b, v6a});

    // Scraping still faces outward: one private address refuses the host.
    const tcp::endpoint loopback{make_address("127.0.0.1"), 443};
    const tcp::endpoint lan{make_address("192.168.1.5"), 443};
    const tcp::endpoint v6_loopback{make_address("::1"), 443};
    CHECK_FALSE(connect_order({v4a, loopback}).has_value());
    CHECK_FALSE(connect_order({lan}).has_value());
    CHECK_FALSE(connect_order({v6_loopback, v6a}).has_value());
}
