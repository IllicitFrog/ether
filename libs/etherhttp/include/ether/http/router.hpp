#pragma once

#include <boost/asio/awaitable.hpp>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include <ether/http/types.hpp>

namespace ether::http {

// Path-template router: literal segments and "{name}" parameter segments.
// Parameters are decoded into a string map and passed to the handler.
class router {
  public:
    using params = std::map<std::string, std::string>;
    using handler = std::function<net::awaitable<response>(const request&, const params&)>;
    // Runs before any matched handler; returning a response short-circuits
    // the request (middleware-style gate).
    using guard = std::function<net::awaitable<std::optional<response>>(const request&)>;

    // Example: add(verb::get, "/api/v1/spaces/{sid}/nodes", handler);
    void add(http::verb method, std::string pattern, handler handle);

    // Registered guards run in registration order before dispatch.
    void use(guard gate);

    // 404/405 problem responses when nothing matches. If matched_route is given
    // it receives the pattern that served the request ("unmatched" is the
    // caller's problem — leave it untouched on failure).
    net::awaitable<response> dispatch(const request& req,
                                      std::string* matched_route = nullptr) const;

    // The path exactly as route matching sees it: percent-decoded, empty
    // segments collapsed. Prefix-based gates (federation signatures,
    // must-change-password) MUST use this, never the raw target — "/​/api/v1/x"
    // and "/api%2Fv1%2Fx" both match routes while failing raw starts_with().
    static std::string normalized_path(const request& req);

  private:
    struct route {
        http::verb method;
        std::string pattern;
        std::vector<std::string> segments;
        handler handle;
    };

    static std::vector<std::string> split_segments(std::string_view path);
    static bool path_matches(const route& route, std::string_view path, params* out);
    const route* match(http::verb method, std::string_view path, params* out) const;

    std::vector<route> routes_;
    std::vector<guard> guards_;
};

} // namespace ether::http
