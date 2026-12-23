#include "ether/sync/scraper.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <mutex>

#include <ether/image/image.hpp>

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

// Request knobs for the shared GET; feeds add the previous round's
// validators so unchanged feeds come back as a cheap 304.
struct get_query {
    std::string_view etag;
    std::string_view last_modified;
    std::string_view user_agent = "EtherRecipeBot/1.0";
    std::string_view accept = "text/html,application/xhtml+xml";
    // Scraping faces arbitrary sites (best-effort, no chain check); known
    // API endpoints (MusicBrainz) verify against the system CA instead.
    bool verify_tls = false;
};

// SSRF guard: scraping faces outward only. Loopback (the ops listener,
// PostgreSQL's socket proxy), RFC1918 and IPv6 ULA/link-local ranges are
// refused — checked per hop, because redirects re-resolve. The allow-loopback
// switch exists for tests ONLY (an in-test ActivityPub peer binds loopback);
// it is never set by server code.
bool g_test_allow_loopback = false;

bool address_public(const asio::ip::address& address) {
    if (address.is_loopback()) {
        return g_test_allow_loopback;
    }
    if (address.is_multicast() || address.is_unspecified()) {
        return false;
    }
    if (address.is_v4()) {
        const auto bytes = address.to_v4().to_bytes();
        // RFC1918 + link-local 169.254/16.
        return !(bytes[0] == 10 || (bytes[0] == 172 && (bytes[1] & 0xf0) == 16) ||
                 (bytes[0] == 192 && bytes[1] == 168) || (bytes[0] == 169 && bytes[1] == 254));
    }
    if (address.to_v6().is_link_local()) {
        return false;
    }
    const auto bytes = address.to_v6().to_bytes();
    if (address.to_v6().is_v4_mapped()) {
        const unsigned char v4 = bytes[12];
        return !(v4 == 10 || v4 == 127 || v4 == 0);
    }
    return (bytes[0] & 0xFE) != 0xFC; // unique-local fc00::/7 out too
}

// Verified TLS path: system CA store, chain checked once at init, hostname
// per request. Known API endpoints only (MusicBrainz); the scraper's
// best-effort default stays verification-free against arbitrary sites.
ssl::context& verified_tls() {
    static ssl::context ctx{ssl::context::tls_client};
    static const bool ready = [] {
        ctx.set_default_verify_paths();
        ctx.set_verify_mode(ssl::context::verify_peer);
        return true;
    }();
    (void)ready;
    return ctx;
}

// GET with redirects; returns nullopt with `why` set on failure. A stale
// 304 counts as a success with no body (feeds only; the recipe path passes
// empty validators and treats anything but 200 as a miss).
net::awaitable<std::optional<fetched_doc>> http_get(const std::string& url, int hops,
                                                    std::string& why, const get_query& q) {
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
    const auto resolved =
        co_await resolver.async_resolve(parts->host, parts->port, asio::use_awaitable);
    std::vector<asio::ip::tcp::endpoint> addresses;
    for (const auto& entry : resolved) {
        addresses.push_back(entry.endpoint());
    }
    const auto endpoints = connect_order(addresses);
    if (!endpoints.has_value()) {
        why = "URL must point at a public host";
        co_return std::nullopt;
    }

    beast::flat_buffer buffer;
    http::request<http::empty_body> req{http::verb::get, parts->target, 11};
    req.set(http::field::host, parts->host);
    req.set(http::field::user_agent, std::string{q.user_agent});
    req.set(http::field::accept, std::string{q.accept});
    if (!q.etag.empty()) {
        req.set(http::field::if_none_match, std::string{q.etag});
    }
    if (!q.last_modified.empty()) {
        req.set(http::field::if_modified_since, std::string{q.last_modified});
    }

    // Pass a parser to async_read: the message overload re-imposes Beast's
    // tiny default body limit and would reject large pages.
    http::response_parser<http::string_body> parser;
    parser.body_limit(kMaxBody);
    http::response<http::string_body> res;

    if (parts->https) {
        beast::ssl_stream<beast::tcp_stream> stream{ex, q.verify_tls ? verified_tls() : tls};
        // Most recipe-site CDNs reject ClientHellos without SNI. The OpenSSL
        // macro's C-style cast fires gcc -Wold-style-cast at the use site.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wold-style-cast"
        if (!SSL_set_tlsext_host_name(static_cast<SSL*>(stream.native_handle()),
                                      parts->host.c_str())) {
            why = "could not set SNI for " + parts->host;
            co_return std::nullopt;
        }
#pragma GCC diagnostic pop
        if (q.verify_tls) {
            // verify_peer alone checks the chain, not the name.
            stream.set_verify_callback(ssl::host_name_verification{parts->host});
        }
        beast::get_lowest_layer(stream).expires_after(kTimeout);
        co_await beast::get_lowest_layer(stream).async_connect(*endpoints, asio::use_awaitable);
        co_await stream.async_handshake(ssl::stream_base::client, asio::use_awaitable);
        co_await http::async_write(stream, req);
        co_await http::async_read(stream, buffer, parser);
        res = parser.release();
        boost::system::error_code ec;
        co_await stream.async_shutdown(asio::redirect_error(asio::use_awaitable, ec));
    } else {
        beast::tcp_stream stream{ex};
        stream.expires_after(kTimeout);
        co_await stream.async_connect(*endpoints, asio::use_awaitable);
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
        // find() first: a null-data view from a missing header would throw
        // in the std::string construction before the emptiness check below.
        const auto loc = res.find(http::field::location);
        const std::string location = loc == res.end() ? std::string{} : std::string{loc->value()};
        if (location.empty()) {
            why = "redirect without a location";
            co_return std::nullopt;
        }
        std::string next = location;
        if (next.substr(0, 4) != "http") {
            next = (parts->https ? "https://" : "http://") + parts->host +
                   (next.front() == '/' ? "" : "/") + next;
        }
        co_return co_await http_get(next, hops + 1, why, q);
    }
    if (status != 200 && status != 304) {
        why = "the site answered HTTP " + std::to_string(status);
        co_return std::nullopt;
    }
    fetched_doc out;
    out.status = static_cast<int>(status);
    // res[field] hands back a null-data view when the header is absent and
    // std::string(nullptr) throws — find() first. ETag/Last-Modified are
    // near-universally absent on plain pages, present on feed responses.
    const auto header = [&res](http::field name) {
        const auto it = res.find(name);
        return it == res.end() ? std::string{} : std::string{it->value()};
    };
    out.mime = header(http::field::content_type);
    if (const auto semicolon = out.mime.find(';'); semicolon != std::string::npos) {
        out.mime.resize(semicolon);
    }
    out.etag = header(http::field::etag);
    out.last_modified = header(http::field::last_modified);
    if (status == 200) {
        out.body = std::move(res.body());
    }
    co_return std::optional<fetched_doc>{std::move(out)};
}

// Sites HTML-encode their JSON-LD text ("Chef John&#39;s", "&nbsp;", "&#8211;").
// Decode numeric and the common named entities; unknown ones stay verbatim.
std::string decode_entities(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    const auto append_utf8 = [&out](unsigned long cp) {
        if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    };
    for (std::size_t i = 0; i < text.size(); i++) {
        if (text[i] != '&') {
            out.push_back(text[i]);
            continue;
        }
        const std::size_t semi = text.find(';', i);
        if (semi == std::string_view::npos || semi - i > 10 || semi == i + 1) {
            out.push_back(text[i]);
            continue;
        }
        const std::string_view ent = text.substr(i + 1, semi - i - 1);
        bool decoded = false;
        if (ent[0] == '#') {
            const std::string_view num = ent.substr(1);
            const bool hex = !num.empty() && (num[0] == 'x' || num[0] == 'X');
            const std::string_view digits = hex ? num.substr(1) : num;
            unsigned long cp = 0;
            bool ok = !digits.empty();
            for (const char c : digits) {
                int digit;
                if (c >= '0' && c <= '9') {
                    digit = c - '0';
                } else if (hex && c >= 'a' && c <= 'f') {
                    digit = c - 'a' + 10;
                } else if (hex && c >= 'A' && c <= 'F') {
                    digit = c - 'A' + 10;
                } else {
                    ok = false;
                    break;
                }
                cp = cp * (hex ? 16 : 10) + static_cast<unsigned long>(digit);
                if (cp > 0x10FFFF) {
                    ok = false;
                    break;
                }
            }
            if (ok) {
                append_utf8(cp);
                decoded = true;
            }
        } else if (ent == "amp") {
            out.push_back('&');
            decoded = true;
        } else if (ent == "quot") {
            out.push_back('"');
            decoded = true;
        } else if (ent == "apos") {
            out.push_back('\'');
            decoded = true;
        } else if (ent == "lt") {
            out.push_back('<');
            decoded = true;
        } else if (ent == "gt") {
            out.push_back('>');
            decoded = true;
        } else if (ent == "nbsp") {
            out.push_back(' ');
            decoded = true;
        }
        if (decoded) {
            i = semi;
        } else {
            out.push_back(text[i]);
        }
    }
    return out;
}

std::string clean_text(std::string_view text) {
    std::string out = decode_entities(text);
    const auto not_space = [](char c) { return c != ' ' && c != '\t' && c != '\r' && c != '\n'; };
    const std::size_t start =
        static_cast<std::size_t>(std::ranges::find_if(out, not_space) - out.begin());
    const std::size_t end = static_cast<std::size_t>(
        std::find_if(out.rbegin(), out.rend(), not_space).base() - out.begin());
    return start < end ? out.substr(start, end - start) : std::string{};
}

void clean_all(std::vector<std::string>& items) {
    for (auto& item : items) {
        item = clean_text(item);
    }
}

std::vector<std::string> strings_from(const json::value& value) {
    std::vector<std::string> out;
    if (value.is_string()) {
        out.push_back(std::string{value.as_string()});
    } else if (value.is_array()) {
        for (const auto& item : value.as_array()) {
            for (const auto& text : strings_from(item)) {
                out.push_back(text);
            }
        }
    } else if (value.is_object()) {
        // Single-object spellings: HowToStep {text}, keywords {text}, ...
        for (const char* key : {"text", "name"}) {
            const auto& text = field(value.as_object(), key);
            if (text.is_string()) {
                out.push_back(std::string{text.as_string()});
                break;
            }
        }
    }
    return out;
}

// Identity of one picture asset: lower-cased URL with the query string
// dropped and WordPress-style size markers stripped ("-225x225.jpg",
// "-scaled.jpg", "img.800x600.jpg"). Sites emit the same photo at several
// sizes as separate URLs; only the marker carries which variant it is.
// `width` picks up the declared size (suffix or w=/width=/resize= query) so
// variants can rank, `sized` says whether this URL itself carries a marker.
int parse_int(std::string_view digits) {
    if (digits.size() > 7) {
        return 0; // no real picture is ten million pixels wide; keep the
                  // accumulator from wrapping on hostile URLs
    }
    int value = 0;
    for (const char c : digits) {
        if (c < '0' || c > '9') {
            return 0;
        }
        value = value * 10 + (c - '0');
    }
    return value;
}

std::string asset_key(std::string_view url, int& width, bool& sized) {
    width = 0;
    sized = false;
    std::string out = lower(url);
    if (const std::size_t query = out.find('?'); query != std::string::npos) {
        std::string_view rest = out;
        std::size_t at = query + 1;
        while (at <= rest.size()) {
            const std::size_t amp = rest.find('&', at);
            const std::string_view pair = std::string_view{rest}.substr(
                at, amp == std::string::npos ? std::string_view::npos : amp - at);
            const std::size_t eq = pair.find('=');
            if (eq != std::string_view::npos) {
                const std::string_view key = pair.substr(0, eq);
                const std::string_view value = pair.substr(eq + 1);
                if (key == "w" || key == "width") {
                    width = std::max(width, parse_int(value));
                    sized = true;
                } else if (key == "resize") {
                    const std::size_t comma = value.find(',');
                    width = std::max(width, parse_int(comma == std::string_view::npos
                                                          ? value
                                                          : value.substr(0, comma)));
                    sized = true;
                }
            }
            if (amp == std::string::npos) {
                break;
            }
            at = amp + 1;
        }
        out.resize(query); // the identity ignores the query
    }
    const std::size_t slash = out.find_last_of('/');
    const std::size_t dot = out.find_last_of('.');
    if (slash != std::string::npos && dot != std::string::npos && dot > slash + 1) {
        std::string_view name = std::string_view{out}.substr(slash + 1, dot - slash - 1);
        if (name.ends_with("-scaled")) {
            // WordPress's "-scaled" recompression: a size variant with no
            // declared width.
            sized = true;
            out = out.substr(0, slash + 1) + std::string{name.substr(0, name.size() - 7)} +
                  out.substr(dot);
        } else {
            // trailing -WxH / .WxH immediately before the extension
            const std::size_t x = name.find_last_of('x');
            if (x != std::string_view::npos) {
                std::size_t end = x;
                while (end + 1 < name.size() && name[end + 1] >= '0' && name[end + 1] <= '9') {
                    end++;
                }
                std::size_t start = x;
                while (start > 0 && name[start - 1] >= '0' && name[start - 1] <= '9') {
                    start--;
                }
                if (end + 1 == name.size() && start < x && start > 0 &&
                    (name[start - 1] == '-' || name[start - 1] == '.')) {
                    const int w = parse_int(name.substr(start, x - start));
                    const int h = parse_int(name.substr(x + 1, end - x));
                    if (w > 0 && h > 0) {
                        width = std::max(width, w);
                        sized = true;
                        out = out.substr(0, slash + 1) + std::string{name.substr(0, start - 1)} +
                              out.substr(dot);
                    }
                }
            }
        }
    }
    return out;
}

// One URL per distinct photo: size variants of the same asset collapse to the
// best variant. The unsuffixed original beats any sized variant (WordPress
// emits downscales only), and among sized variants the wider one wins.
std::vector<std::string> collapse_variants(const std::vector<std::string>& urls) {
    struct asset {
        std::string url;
        std::string key;
        int width{0};
        bool sized{false};
    };
    std::vector<asset> assets;
    for (const std::string& url : urls) {
        int width = 0;
        bool sized = false;
        const std::string key = asset_key(url, width, sized);
        const auto found = std::find_if(assets.begin(), assets.end(),
                                        [&key](const asset& a) { return a.key == key; });
        if (found == assets.end()) {
            assets.push_back({url, key, width, sized});
            continue;
        }
        // The unsuffixed original beats any sized variant (WordPress emits
        // downscales only); among sized variants the wider one wins.
        if (!sized && found->sized) {
            *found = {url, key, width, sized};
        } else if (sized && found->sized && width > found->width) {
            *found = {url, key, width, sized};
        }
    }
    std::vector<std::string> out;
    for (const auto& a : assets) {
        out.push_back(a.url);
    }
    if (out.size() > 8) {
        out.resize(8);
    }
    return out;
}

// Image values arrive as URLs or as ImageObject {url|contentUrl}; collect
// every http(s) URL, size variants collapsed, hero first.
std::vector<std::string> image_urls_from(const json::value& value) {
    std::vector<std::string> raw;
    const auto push = [&](const json::value& item) {
        if (!item.is_string()) {
            return;
        }
        const std::string url{item.as_string()};
        if (url.substr(0, 4) != "http" || url.size() > 2000) {
            return;
        }
        raw.push_back(url);
    };
    const auto walk = [&](const json::value& item, auto& self) -> void {
        if (item.is_string()) {
            push(item);
        } else if (item.is_array()) {
            for (const auto& entry : item.as_array()) {
                self(entry, self);
            }
        } else if (item.is_object()) {
            const auto& obj = item.as_object();
            for (const char* key : {"url", "contentUrl"}) {
                const auto& url = field(obj, key);
                if (url.is_string()) {
                    push(url);
                    break;
                }
            }
        }
    };
    walk(value, walk);
    return collapse_variants(raw);
}

// NutritionInformation uses camelCase keys; present them in a stable order.
std::vector<std::pair<std::string, std::string>> nutrition_from(const json::object& recipe) {
    const auto& value = field(recipe, "nutrition");
    if (!value.is_object()) {
        return {};
    }
    static constexpr std::pair<const char*, const char*> kFields[] = {
        {"calories", "calories"},
        {"proteinContent", "protein"},
        {"fatContent", "fat"},
        {"saturatedFatContent", "saturated fat"},
        {"carbohydrateContent", "carbs"},
        {"fiberContent", "fiber"},
        {"sugarContent", "sugar"},
        {"sodiumContent", "sodium"},
        {"cholesterolContent", "cholesterol"},
        {"servingSize", "serving size"},
    };
    std::vector<std::pair<std::string, std::string>> out;
    const auto& obj = value.as_object();
    for (const auto& [key, label] : kFields) {
        const auto& entry = field(obj, key);
        if (entry.is_string() && !entry.as_string().empty()) {
            out.emplace_back(label, std::string{entry.as_string()});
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

// Last-resort picture sources for sites whose JSON-LD has no image:
// <meta property="og:image" content="..."> tags.
std::vector<std::string> meta_images(const std::string& html) {
    std::vector<std::string> out;
    std::size_t at = 0;
    while (out.size() < 4) {
        const std::size_t tag = ifind(html, "<meta", at);
        if (tag == std::string::npos) {
            break;
        }
        const std::size_t end = html.find('>', tag);
        if (end == std::string::npos) {
            break;
        }
        at = end + 1;
        const std::string_view element{html.data() + tag, end - tag};
        if (ifind(element, "og:image") == std::string_view::npos &&
            ifind(element, "twitter:image") == std::string_view::npos) {
            continue;
        }
        const std::size_t content = ifind(element, "content=\"");
        if (content == std::string_view::npos) {
            continue;
        }
        const std::size_t url_start = content + 9;
        const std::size_t url_end = element.find('"', url_start);
        if (url_end == std::string_view::npos) {
            continue;
        }
        const std::string url{element.substr(url_start, url_end - url_start)};
        if (url.substr(0, 4) == "http" && url.size() <= 2000 &&
            std::find(out.begin(), out.end(), url) == out.end()) {
            out.push_back(url);
        }
    }
    return out;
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
        out.title = clean_text(first_string(field(*recipe, "name")));
        // The page description is marketing prose ("the story"), not recipe
        // data: ingredients and steps are what we keep.
        out.ingredients = strings_from(field(*recipe, "recipeIngredient"));
        out.steps = strings_from(field(*recipe, "recipeInstructions"));
        out.servings = clean_text(first_string(field(*recipe, "recipeYield")));
        out.image_urls = image_urls_from(field(*recipe, "image"));
        if (out.image_urls.empty()) {
            out.image_urls = image_urls_from(field(*recipe, "thumbnailUrl"));
        }
        if (out.image_urls.empty()) {
            out.image_urls = collapse_variants(meta_images(html));
        }
        out.nutrition = nutrition_from(*recipe);
        out.prep_minutes = iso8601_minutes(first_string(field(*recipe, "prepTime")));
        out.cook_minutes = iso8601_minutes(first_string(field(*recipe, "cookTime")));
        for (const auto& keyword : strings_from(field(*recipe, "keywords"))) {
            out.tags.push_back(clean_text(keyword));
        }
        for (const auto& category : strings_from(field(*recipe, "recipeCategory"))) {
            out.tags.push_back(clean_text(category));
        }
        clean_all(out.ingredients);
        clean_all(out.steps);
        for (auto& [label, value] : out.nutrition) {
            value = clean_text(value);
        }
        out.tags.erase(std::remove_if(out.tags.begin(), out.tags.end(),
                                      [](const std::string& entry) { return entry.empty(); }),
                       out.tags.end());
        if (!out.title.empty() && !out.ingredients.empty()) {
            out.found = true;
            return out;
        }
    }
    out.error = "no recipe found on that page";
    return out;
}

} // namespace

std::optional<std::vector<asio::ip::tcp::endpoint>>
connect_order(const std::vector<asio::ip::tcp::endpoint>& resolved) {
    std::vector<asio::ip::tcp::endpoint> v4;
    std::vector<asio::ip::tcp::endpoint> rest;
    for (const auto& endpoint : resolved) {
        if (!address_public(endpoint.address())) {
            return std::nullopt;
        }
        (endpoint.address().is_v4() ? v4 : rest).push_back(endpoint);
    }
    v4.insert(v4.end(), rest.begin(), rest.end());
    return v4;
}

// Exported conditional GET for feeds: feed-flavoured accept header and UA.
// This must be a coroutine, not a plain return of http_get's awaitable: the
// query temporary would die in fetch_doc's stack frame before the suspended
// coroutine ever resumes and reads its parameters.
net::awaitable<std::optional<fetched_doc>> fetch_doc(const std::string& url, std::string_view etag,
                                                     std::string_view last_modified,
                                                     std::string& why) {
    const get_query query{
        .etag = etag,
        .last_modified = last_modified,
        .user_agent = "EtherFeedsBot/1.0",
        .accept = "application/rss+xml, application/atom+xml, "
                  "application/xml, text/xml, */*",
    };
    co_return co_await http_get(url, 0, why, query);
}

// MusicBrainz's fair-use policy: at most 1 request per second, sustained.
constexpr auto kMbInterval = std::chrono::milliseconds{1100};

// The allowlist is the SSRF story for lookups: the URL is built from user
// input (search terms), so only the two known API hosts may be reached, and
// address_public re-checks every hop the redirect chain resolves.
bool mb_host_allowed(std::string_view host) {
    return host == "musicbrainz.org" || host == "coverartarchive.org";
}

net::awaitable<std::optional<fetched_doc>> fetch_mb(const std::string& url,
                                                    std::string_view user_agent, std::string& why) {
    const auto parts = parse_url(url);
    if (!parts.has_value() || !parts->https || !mb_host_allowed(parts->host)) {
        why = "MusicBrainz lookups reach https://musicbrainz.org and "
              "https://coverartarchive.org only";
        co_return std::nullopt;
    }
    // Reserve a slot serialized under a plain mutex (no io inside the lock):
    // callers queue up and each waits for its own turn.
    static std::mutex mb_gate;
    static std::chrono::steady_clock::time_point mb_next{};
    const auto ready = [&] {
        const std::lock_guard lock{mb_gate};
        const auto now = std::chrono::steady_clock::now();
        const auto when = std::max(now, mb_next);
        mb_next = when + kMbInterval;
        return when;
    }();
    const auto wait = ready - std::chrono::steady_clock::now();
    if (wait > std::chrono::steady_clock::duration::zero()) {
        auto ex = co_await asio::this_coro::executor;
        asio::steady_timer timer{ex, ready};
        co_await timer.async_wait(asio::use_awaitable);
    }
    const get_query query{
        .etag = {},
        .last_modified = {},
        .user_agent = user_agent,
        .accept = "application/json",
        .verify_tls = true,
    };
    co_return co_await http_get(url, 0, why, query);
}

scraped_recipe parse_recipe_json_ld(std::string_view html) {
    return from_json_ld(std::string{html});
}

bool usable_recipe_image(std::string_view mime, std::span<const std::byte> bytes) {
    if (!mime.starts_with("image/")) {
        return false;
    }
    const auto meta = image::extract_meta(bytes);
    if (!meta.has_value()) {
        // stb cannot probe avif; a plain size floor keeps 1-byte "images" out.
        return mime == "image/avif" && bytes.size() >= 1024;
    }
    return std::min(meta->width, meta->height) >= kMinRecipeImageSide;
}

net::awaitable<scraped_recipe> scrape_recipe(std::string_view url) {
    scraped_recipe out;
    if (url.empty() || url.size() > 2000) {
        out.error = "url must be 1..2000 characters";
        co_return out;
    }
    std::string why = "could not reach the site";
    const auto page = co_await http_get(std::string{url}, 0, why, {});
    if (!page.has_value() || page->status != 200) {
        out.error =
            page.has_value() ? "the site answered HTTP " + std::to_string(page->status) : why;
        co_return out;
    }
    co_return from_json_ld(page->body);
}

net::awaitable<std::optional<fetched_image>> fetch_recipe_image(std::string_view url) {
    if (url.empty() || url.size() > 2000) {
        co_return std::nullopt;
    }
    std::string why;
    const auto fetched = co_await http_get(std::string{url}, 0, why, {});
    if (!fetched.has_value() || fetched->status != 200) {
        co_return std::nullopt;
    }
    co_return fetched_image{.mime = std::move(fetched->mime), .bytes = std::move(fetched->body)};
}

// ---- fediverse transport -------------------------------------------------------
// ActivityPub needs three shapes the RSS scrapers do not have: an AP-Accept
// GET for actor/object documents, a POST that carries HTTP Signatures (and
// must NOT follow redirects — the signature binds the target), and a
// streaming GET that hands media slices to a sink instead of buffering them.

constexpr auto kFediverseTimeout = std::chrono::seconds{20};
constexpr auto kMediaTimeout = std::chrono::minutes{10};
// Remote media can be huge; the per-user cache cap is enforced by the caller,
// the transport only refuses absurd bodies.
constexpr std::uint64_t kMaxMediaBytes = 2ull * 1024 * 1024 * 1024;

constexpr std::string_view kActivityAccept =
    "application/ld+json; profile=\"https://www.w3.org/ns/activitystreams\", "
    "application/activity+json, application/json";

// One resolved+guarded request. POSTs never follow redirects (the signature
// binds the target); GETs do. Returns the final status, mime and body.
net::awaitable<std::optional<fetched_doc>>
ap_request(const std::string& url, int hops, bool follow_redirects, http::verb method,
           const std::map<std::string, std::string>& headers, const std::string& body,
           std::string& why) {
    const auto parts = parse_url(url);
    if (!parts.has_value()) {
        why = "URL must start with http:// or https://";
        co_return std::nullopt;
    }
    static ssl::context tls{ssl::context::tls_client};
    tls.set_verify_mode(ssl::verify_none);

    auto ex = co_await asio::this_coro::executor;
    asio::ip::tcp::resolver resolver{ex};
    const auto resolved =
        co_await resolver.async_resolve(parts->host, parts->port, asio::use_awaitable);
    std::vector<asio::ip::tcp::endpoint> addresses;
    for (const auto& entry : resolved) {
        addresses.push_back(entry.endpoint());
    }
    const auto endpoints = connect_order(addresses);
    if (!endpoints.has_value()) {
        why = "URL must point at a public host";
        co_return std::nullopt;
    }

    http::request<http::string_body> req{method, parts->target, 11};
    req.set(http::field::host, parts->host);
    req.set(http::field::user_agent, "EtherFediverseBot/1.0");
    for (const auto& [name, value] : headers) {
        req.set(name, value);
    }
    req.body() = body;
    req.prepare_payload();

    beast::flat_buffer buffer;
    http::response_parser<http::string_body> parser;
    parser.body_limit(kMaxBody);
    auto exchange = [&](auto& stream) -> net::awaitable<void> {
        beast::get_lowest_layer(stream).expires_after(kFediverseTimeout);
        // http_get connects explicitly too — without this, the write goes
        // through an unconnected socket and OpenSSL reports "uninitialized".
        co_await beast::get_lowest_layer(stream).async_connect(*endpoints, net::use_awaitable);
        co_await http::async_write(stream, req);
        co_await http::async_read(stream, buffer, parser);
    };
    if (parts->https) {
        beast::ssl_stream<beast::tcp_stream> stream{ex, tls};
        std::fprintf(stderr, "ap: ssl stream constructed\n");
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wold-style-cast"
        if (!SSL_set_tlsext_host_name(static_cast<SSL*>(stream.native_handle()),
                                      parts->host.c_str())) {
            why = "could not set SNI for " + parts->host;
            co_return std::nullopt;
        }
#pragma GCC diagnostic pop
        std::fprintf(stderr, "ap: sni set, connecting\n");
        try {
            beast::get_lowest_layer(stream).expires_after(kFediverseTimeout);
            // http_get connects explicitly too — without this, the write goes
            // through an unconnected socket and OpenSSL reports "uninitialized".
            co_await beast::get_lowest_layer(stream).async_connect(*endpoints, net::use_awaitable);
            // The client handshake MUST precede any write — writing through
            // an unhandshaken SSL is what OpenSSL calls "uninitialized".
            co_await stream.async_handshake(ssl::stream_base::client, net::use_awaitable);
            co_await http::async_write(stream, req);
            co_await http::async_read(stream, buffer, parser);
        } catch (const std::exception& err) {
            why = err.what();
            co_return std::nullopt;
        }
        boost::system::error_code ec;
        co_await stream.async_shutdown(asio::redirect_error(asio::use_awaitable, ec));
    } else {
        beast::tcp_stream stream{ex};
        co_await exchange(stream);
    }

    const auto status = parser.get().result_int();
    if (status >= 301 && status <= 308) {
        const auto loc = parser.get().find(http::field::location);
        const std::string location =
            loc == parser.get().end() ? std::string{} : std::string{loc->value()};
        if (!follow_redirects || hops >= kMaxRedirects || location.empty()) {
            why = location.empty() ? "redirect without a location" : "too many redirects";
            co_return std::nullopt;
        }
        std::string next = location;
        if (next.substr(0, 4) != "http") {
            next = (parts->https ? "https://" : "http://") + parts->host +
                   (next.front() == '/' ? "" : "/") + next;
        }
        co_return co_await ap_request(next, hops + 1, follow_redirects, method, headers, body, why);
    }

    fetched_doc out;
    out.status = static_cast<int>(status);
    const auto header = [&parser](http::field name) {
        const auto it = parser.get().find(name);
        return it == parser.get().end() ? std::string{} : std::string{it->value()};
    };
    out.mime = header(http::field::content_type);
    if (const auto semicolon = out.mime.find(';'); semicolon != std::string::npos) {
        out.mime.resize(semicolon);
    }
    out.body = parser.release().body();
    co_return out;
}

net::awaitable<std::optional<fetched_doc>> fetch_activity_doc(const std::string& url,
                                                              std::string& why) {
    // co_await, not delegation: delegating destroys this frame — and the
    // locals ap_request holds by reference — at the initial suspend.
    auto result = co_await ap_request(url, 0, true, http::verb::get,
                                      {{"Accept", std::string{kActivityAccept}}}, {}, why);
    co_return result;
}

net::awaitable<std::optional<fetched_doc>>
post_signed_activity(const std::string& url,
                     const std::map<std::string, std::string>& signed_headers,
                     const std::string& body, std::string& why) {
    // Content-Type is not signed, so it is set here; Date/Digest/Signature
    // arrive pre-built (they were signed over the exact wire values).
    auto headers = signed_headers;
    headers["Content-Type"] =
        "application/ld+json; profile=\"https://www.w3.org/ns/activitystreams\"";
    auto result = co_await ap_request(url, 0, false, http::verb::post, headers, body, why);
    co_return result;
}

net::awaitable<bool>
fetch_media_stream(const std::string& url, std::string& mime,
                   const std::function<net::awaitable<bool>(std::span<const std::byte>)>& sink,
                   std::string& why) {
    const auto parts = parse_url(url);
    if (!parts.has_value()) {
        why = "URL must start with http:// or https://";
        co_return false;
    }
    static ssl::context tls{ssl::context::tls_client};
    tls.set_verify_mode(ssl::verify_none);

    auto ex = co_await asio::this_coro::executor;
    asio::ip::tcp::resolver resolver{ex};
    const auto resolved =
        co_await resolver.async_resolve(parts->host, parts->port, asio::use_awaitable);
    std::vector<asio::ip::tcp::endpoint> addresses;
    for (const auto& entry : resolved) {
        addresses.push_back(entry.endpoint());
    }
    const auto endpoints = connect_order(addresses);
    if (!endpoints.has_value()) {
        why = "URL must point at a public host";
        co_return false;
    }

    // Media can be huge: buffer_body parser, slices handed to the sink. The
    // need_buffer error is buffer_body's normal "slice full" signal.
    http::response_parser<http::buffer_body> parser;
    parser.body_limit(kMaxMediaBytes);
    std::uint64_t received = 0;
    bool ok = false;

    auto read_stream = [&](auto& stream) -> net::awaitable<void> {
        beast::flat_buffer buffer;
        constexpr std::size_t kSlice = 256 * 1024;
        std::vector<char> chunk(kSlice);
        for (;;) {
            parser.get().body().data = chunk.data();
            parser.get().body().size = chunk.size();
            try {
                co_await http::async_read(stream, buffer, parser, net::use_awaitable);
            } catch (const beast::system_error& err) {
                if (err.code() != http::error::need_buffer) {
                    throw;
                }
            }
            if (parser.get().find(http::field::content_type) != parser.get().end() &&
                mime.empty()) {
                const auto ct = parser.get()[http::field::content_type];
                mime = std::string{ct.data(), ct.size()};
                if (const auto semicolon = mime.find(';'); semicolon != std::string::npos) {
                    mime.resize(semicolon);
                }
            }
            if (parser.is_done()) {
                break;
            }
            const std::size_t got = chunk.size() - parser.get().body().size;
            if (got == 0) {
                break;
            }
            received += got;
            if (received > kMaxMediaBytes) {
                throw std::runtime_error{"media exceeds the cache transport cap"};
            }
            if (parser.get().result_int() != 200) {
                throw std::runtime_error{"the site answered HTTP " +
                                         std::to_string(parser.get().result_int())};
            }
            if (!co_await sink(std::span{reinterpret_cast<const std::byte*>(chunk.data()), got})) {
                throw std::runtime_error{"cache sink refused the slice"};
            }
        }
        if (parser.get().result_int() != 200) {
            throw std::runtime_error{"the site answered HTTP " +
                                     std::to_string(parser.get().result_int())};
        }
        ok = true;
    };

    try {
        if (parts->https) {
            beast::ssl_stream<beast::tcp_stream> stream{ex, tls};
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wold-style-cast"
            if (!SSL_set_tlsext_host_name(static_cast<SSL*>(stream.native_handle()),
                                          parts->host.c_str())) {
                why = "could not set SNI for " + parts->host;
                co_return false;
            }
#pragma GCC diagnostic pop
            beast::get_lowest_layer(stream).expires_after(kMediaTimeout);
            co_await beast::get_lowest_layer(stream).async_connect(*endpoints, asio::use_awaitable);
            co_await stream.async_handshake(ssl::stream_base::client, asio::use_awaitable);
            http::request<http::empty_body> req{http::verb::get, parts->target, 11};
            req.set(http::field::host, parts->host);
            req.set(http::field::user_agent, "EtherFediverseBot/1.0");
            co_await http::async_write(stream, req);
            co_await read_stream(stream);
        } else {
            beast::tcp_stream stream{ex};
            stream.expires_after(kMediaTimeout);
            co_await stream.async_connect(*endpoints, asio::use_awaitable);
            http::request<http::empty_body> req{http::verb::get, parts->target, 11};
            req.set(http::field::host, parts->host);
            req.set(http::field::user_agent, "EtherFediverseBot/1.0");
            co_await http::async_write(stream, req);
            co_await read_stream(stream);
        }
        co_return ok;
    } catch (const std::exception& err) {
        why = err.what();
        co_return false;
    }
}

// Tests only: let the SSRF guard accept loopback so an in-test ActivityPub
// peer can bind 127.0.0.1. Server code never calls this.
void set_guard_allow_loopback(bool allowed) {
    g_test_allow_loopback = allowed;
}

} // namespace ether::sync
