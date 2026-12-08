#include "ether/sync/scraper.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>

#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/asio/this_coro.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/ssl.hpp>
#include <boost/json.hpp>
#include <openssl/ssl.h>

namespace ether::sync {

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
namespace ssl = asio::ssl;
namespace json = boost::json;

namespace {

constexpr std::size_t kMaxBody = 4 * 1024 * 1024;
constexpr auto kTimeout = std::chrono::seconds{15};
constexpr int kMaxRedirects = 3;

std::string lower(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (const char c : s) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    return out;
}

// Finds `needle` case-insensitively starting at `from`.
std::size_t ifind(std::string_view haystack, std::string_view needle, std::size_t from = 0) {
    if (needle.empty() || haystack.size() < needle.size()) {
        return std::string_view::npos;
    }
    for (std::size_t i = from; i <= haystack.size() - needle.size(); i++) {
        if (lower(haystack.substr(i, needle.size())) == needle) {
            return i;
        }
    }
    return std::string_view::npos;
}

struct url_parts {
    bool https{false};
    std::string host;
    std::string port;
    std::string target;
};

std::optional<url_parts> parse_url(const std::string& url) {
    const std::string_view view = url;
    std::size_t host_start = 0;
    bool https = false;
    if (view.substr(0, 8) == "https://") {
        https = true;
        host_start = 8;
    } else if (view.substr(0, 7) == "http://") {
        host_start = 7;
    } else {
        return std::nullopt;
    }
    const std::size_t path_at = view.find('/', host_start);
    url_parts out;
    out.https = https;
    const std::string hostport = std::string{path_at == std::string_view::npos
                                                 ? view.substr(host_start)
                                                 : view.substr(host_start, path_at - host_start)};
    const std::size_t colon = hostport.find(':');
    if (colon != std::string::npos) {
        out.host = hostport.substr(0, colon);
        out.port = hostport.substr(colon + 1);
    } else {
        out.host = hostport;
        out.port = https ? "443" : "80";
    }
    if (out.host.empty()) {
        return std::nullopt;
    }
    out.target = path_at == std::string_view::npos ? "/" : std::string{view.substr(path_at)};
    return out;
}

const json::value& field(const json::object& obj, const char* key) {
    static const json::value null;
    const auto* value = obj.if_contains(key);
    return value == nullptr ? null : *value;
}

// GET with redirects; returns nullopt with `why` set on failure.
net::awaitable<std::optional<std::string>> http_get(const std::string& url, int hops,
                                                    std::string& why) {
    const auto parts = parse_url(url);
    if (!parts.has_value()) {
        why = "URL must start with http:// or https://";
        co_return std::nullopt;
    }
    // Scraping is best-effort against arbitrary sites: no chain verification.
    static ssl::context tls{ssl::context::tls_client};
    tls.set_verify_mode(ssl::verify_none);

    auto ex = co_await asio::this_coro::executor;
    asio::ip::tcp::resolver resolver{ex};
    const auto endpoints =
        co_await resolver.async_resolve(parts->host, parts->port, asio::use_awaitable);

    beast::flat_buffer buffer;
    http::request<http::empty_body> req{http::verb::get, parts->target, 11};
    req.set(http::field::host, parts->host);
    req.set(http::field::user_agent, "EtherRecipeBot/1.0");
    req.set(http::field::accept, "text/html,application/xhtml+xml");

    // Pass a parser to async_read: the message overload re-imposes Beast's
    // tiny default body limit and would reject large pages.
    http::response_parser<http::string_body> parser;
    parser.body_limit(kMaxBody);
    http::response<http::string_body> res;

    if (parts->https) {
        beast::ssl_stream<beast::tcp_stream> stream{ex, tls};
        // Most recipe-site CDNs reject ClientHellos without SNI.
        if (!SSL_set_tlsext_host_name(static_cast<SSL*>(stream.native_handle()),
                                      parts->host.c_str())) {
            why = "could not set SNI for " + parts->host;
            co_return std::nullopt;
        }
        beast::get_lowest_layer(stream).expires_after(kTimeout);
        co_await beast::get_lowest_layer(stream).async_connect(endpoints, asio::use_awaitable);
        co_await stream.async_handshake(ssl::stream_base::client, asio::use_awaitable);
        co_await http::async_write(stream, req);
        co_await http::async_read(stream, buffer, parser);
        res = parser.release();
        boost::system::error_code ec;
        co_await stream.async_shutdown(asio::redirect_error(asio::use_awaitable, ec));
    } else {
        beast::tcp_stream stream{ex};
        stream.expires_after(kTimeout);
        co_await stream.async_connect(endpoints, asio::use_awaitable);
        co_await http::async_write(stream, req);
        co_await http::async_read(stream, buffer, parser);
        res = parser.release();
    }

    const auto status = res.result_int();
    if (status >= 301 && status <= 308) {
        if (hops >= kMaxRedirects) {
            why = "too many redirects";
            co_return std::nullopt;
        }
        const std::string location = std::string{res[http::field::location]};
        if (location.empty()) {
            why = "redirect without a location";
            co_return std::nullopt;
        }
        std::string next = location;
        if (next.substr(0, 4) != "http") {
            next = (parts->https ? "https://" : "http://") + parts->host +
                   (next.front() == '/' ? "" : "/") + next;
        }
        co_return co_await http_get(next, hops + 1, why);
    }
    if (status != 200) {
        why = "the site answered HTTP " + std::to_string(status);
        co_return std::nullopt;
    }
    co_return std::optional<std::string>{res.body()};
}

std::vector<std::string> strings_from(const json::value& value) {
    std::vector<std::string> out;
    if (value.is_string()) {
        out.push_back(std::string{value.as_string()});
    } else if (value.is_array()) {
        for (const auto& item : value.as_array()) {
            if (item.is_string()) {
                out.push_back(std::string{item.as_string()});
            } else if (item.is_object()) {
                for (const char* key : {"text", "name"}) {
                    const auto& text = field(item.as_object(), key);
                    if (text.is_string()) {
                        out.push_back(std::string{text.as_string()});
                        break;
                    }
                }
            }
        }
    }
    return out;
}

std::string first_string(const json::value& value) {
    const auto strings = strings_from(value);
    return strings.empty() ? std::string{} : strings.front();
}

// "PT1H30M" / "PT45M" -> minutes.
int iso8601_minutes(const std::string& duration) {
    int minutes = 0;
    int number = 0;
    bool have_number = false;
    for (const char c : duration) {
        if (std::isdigit(static_cast<unsigned char>(c))) {
            number = number * 10 + (c - '0');
            have_number = true;
        } else if (have_number) {
            if (c == 'H') {
                minutes += number * 60;
            } else if (c == 'M') {
                minutes += number;
            }
            number = 0;
            have_number = false;
        }
    }
    return minutes;
}

const json::object* find_recipe_object(const json::value& value) {
    if (value.is_object()) {
        const auto& obj = value.as_object();
        bool is_recipe = false;
        for (const auto& t : strings_from(field(obj, "@type"))) {
            if (lower(t) == "recipe") {
                is_recipe = true;
            }
        }
        if (is_recipe) {
            return &obj;
        }
        if (const auto* found = find_recipe_object(field(obj, "@graph")); found != nullptr) {
            return found;
        }
    } else if (value.is_array()) {
        for (const auto& item : value.as_array()) {
            if (const auto* found = find_recipe_object(item); found != nullptr) {
                return found;
            }
        }
    }
    return nullptr;
}

scraped_recipe from_json_ld(const std::string& html) {
    scraped_recipe out;
    std::size_t at = 0;
    while (true) {
        const std::size_t script = ifind(html, "<script", at);
        if (script == std::string::npos) {
            break;
        }
        const std::size_t end = ifind(html, "</script", script);
        if (end == std::string::npos) {
            break;
        }
        at = end + 8;
        const std::string tag = lower(html.substr(script, end - script));
        if (tag.find("application/ld+json") == std::string::npos) {
            continue;
        }
        const std::size_t body_start = html.find('>', script);
        if (body_start == std::string::npos || body_start > end) {
            continue;
        }
        const std::string body = html.substr(body_start + 1, end - body_start - 1);
        boost::system::error_code ec;
        const auto parsed = json::parse(body, ec);
        if (ec) {
            continue;
        }
        const json::object* recipe = find_recipe_object(parsed);
        if (recipe == nullptr) {
            continue;
        }
        out.title = first_string(field(*recipe, "name"));
        out.description = first_string(field(*recipe, "description"));
        out.ingredients = strings_from(field(*recipe, "recipeIngredient"));
        out.steps = strings_from(field(*recipe, "recipeInstructions"));
        out.servings = first_string(field(*recipe, "recipeYield"));
        out.image_url = first_string(field(*recipe, "image"));
        out.prep_minutes = iso8601_minutes(first_string(field(*recipe, "prepTime")));
        out.cook_minutes = iso8601_minutes(first_string(field(*recipe, "cookTime")));
        for (const auto& keyword : strings_from(field(*recipe, "keywords"))) {
            out.tags.push_back(keyword);
        }
        for (const auto& category : strings_from(field(*recipe, "recipeCategory"))) {
            out.tags.push_back(category);
        }
        if (!out.title.empty() && !out.ingredients.empty()) {
            out.found = true;
            return out;
        }
    }
    out.error = "no recipe found on that page";
    return out;
}

} // namespace

net::awaitable<scraped_recipe> scrape_recipe(std::string_view url) {
    scraped_recipe out;
    if (url.empty() || url.size() > 2000) {
        out.error = "url must be 1..2000 characters";
        co_return out;
    }
    std::string why = "could not reach the site";
    const auto body = co_await http_get(std::string{url}, 0, why);
    if (!body.has_value()) {
        out.error = why;
        co_return out;
    }
    co_return from_json_ld(*body);
}

} // namespace ether::sync
