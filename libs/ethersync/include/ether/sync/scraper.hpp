#pragma once

#include <boost/asio/awaitable.hpp>
#include <string>
#include <string_view>
#include <vector>

namespace ether::sync {

namespace net = boost::asio;

// What `scrape_recipe` extracted from a page (schema.org Recipe JSON-LD,
// which the popular recipe sites embed).
struct scraped_recipe {
    std::string title;
    std::string description;
    std::vector<std::string> ingredients;
    std::vector<std::string> steps;
    std::vector<std::string> tags;
    std::string servings;
    std::string image_url;
    int prep_minutes{0};
    int cook_minutes{0};
    bool found{false};
    std::string error; // human-readable reason when found == false
};

net::awaitable<scraped_recipe> scrape_recipe(std::string_view url);

} // namespace ether::sync
