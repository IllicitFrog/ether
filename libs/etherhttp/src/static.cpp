#include "ether/http/static.hpp"

#include "ether/http/problem.hpp"

#include <boost/url.hpp>
#include <fstream>
#include <map>
#include <spdlog/spdlog.h>
#include <string_view>

namespace ether::http {

namespace {

std::string_view mime_for(const std::filesystem::path& path) {
    static const std::map<std::string, std::string_view> kTypes = {
        {".html", "text/html; charset=utf-8"},
        {".js", "text/javascript; charset=utf-8"},
        {".mjs", "text/javascript; charset=utf-8"},
        {".css", "text/css; charset=utf-8"},
        {".json", "application/json"},
        {".svg", "image/svg+xml"},
        {".png", "image/png"},
        {".jpg", "image/jpeg"},
        {".jpeg", "image/jpeg"},
        {".gif", "image/gif"},
        {".ico", "image/x-icon"},
        {".woff2", "font/woff2"},
        {".woff", "font/woff"},
        {".txt", "text/plain; charset=utf-8"},
        {".webp", "image/webp"},
        {".map", "application/json"},
    };
    const auto it = kTypes.find(path.extension().string());
    return it != kTypes.end() ? it->second : "application/octet-stream";
}

void apply_security_headers(response& res, const std::string& frame_origin) {
    // The embedded office editor (when configured) is the one deliberate
    // exception to the single-origin policy: its page runs in a frame and
    // is bootstrapped by a cross-origin form POST.
    const std::string frame = frame_origin.empty() ? "" : " " + frame_origin;
    res.set(http::field::content_security_policy,
            "default-src 'self'; script-src 'self'; style-src 'self'; img-src 'self' data:; "
            "font-src 'self'; connect-src 'self' ws: wss:; frame-ancestors 'none'; "
            "base-uri 'none'; frame-src 'self'" +
                frame + "; form-action 'self'" + frame);
    res.set(http::field::x_content_type_options, "nosniff");
    res.set(http::field::x_frame_options, "DENY");
    res.set(http::field::referrer_policy, "no-referrer");
    res.set("Permissions-Policy", "camera=(), microphone=(), geolocation=()");
}

std::optional<std::vector<std::byte>> read_file(const std::filesystem::path& path) {
    std::ifstream in{path, std::ios::binary};
    if (!in) {
        return std::nullopt;
    }
    std::vector<std::byte> out;
    for (std::istreambuf_iterator<char> it{in}, end; it != end; ++it) {
        out.push_back(static_cast<std::byte>(static_cast<unsigned char>(*it)));
    }
    return out;
}

response file_response(const std::filesystem::path& path, const std::string& route_prefix,
                       const std::string& frame_origin) {
    response res{http::status::ok, 11};
    res.set(http::field::content_type, mime_for(path));
    // Hashed build assets are immutable; everything else revalidates.
    if (route_prefix.rfind("/assets/", 0) == 0) {
        res.set(http::field::cache_control, "public, max-age=31536000, immutable");
    } else {
        res.set(http::field::cache_control, "no-cache");
    }
    apply_security_headers(res, frame_origin);
    auto bytes = read_file(path);
    res.body().assign(reinterpret_cast<const char*>(bytes->data()), bytes->size());
    res.prepare_payload();
    return res;
}

} // namespace

void serve_directory(router& routes, const std::filesystem::path& web_root,
                     const std::string& frame_origin) {
    // Compare against the canonical root, or relative config paths make every
    // resolved target look like an escape.
    const std::filesystem::path root = std::filesystem::weakly_canonical(web_root);
    const std::string origin = frame_origin; // captured per-route below
    const auto serve = [&routes](const char* pattern, auto handler) {
        routes.add(http::verb::get, pattern, handler);
        routes.add(http::verb::head, pattern, handler);
    };
    serve("/", [root, origin](const request&, const router::params&) -> net::awaitable<response> {
        const auto index = root / "index.html";
        if (!std::filesystem::is_regular_file(index)) {
            throw http_error{http::status::not_found, "No web UI installed"};
        }
        co_return file_response(index, "/", origin);
    });

    serve("/{a}",
          [root, origin](const request& req, const router::params& p) -> net::awaitable<response> {
              const auto parsed = boost::urls::parse_origin_form(req.target());
              const std::string a = p.at("a");
              if (a.rfind("api", 0) == 0 ||
                  (parsed.has_value() && parsed->path().size() > 1 &&
                   std::string_view{parsed->path()}.substr(1, 3) == "api")) {
                  co_return make_problem(http::status::not_found, "Not Found");
              }
              const std::filesystem::path candidate = root / a;
              // path traversal guard: resolved target must stay inside root
              std::error_code ec;
              const auto resolved = std::filesystem::weakly_canonical(candidate, ec);
              if (ec || !std::string_view{resolved.string()}.starts_with(root.string()) ||
                  a.find("..") != std::string::npos) {
                  co_return make_problem(http::status::bad_request, "Invalid path");
              }
              if (std::filesystem::is_regular_file(candidate)) {
                  co_return file_response(candidate, "/" + a, origin);
              }
              const auto index = root / "index.html";
              if (std::filesystem::is_regular_file(index)) {
                  co_return file_response(index, "/" + a, origin); // SPA fallback
              }
              co_return make_problem(http::status::not_found, "Not Found");
          });

    serve("/{a}/{b}",
          [root, origin](const request&, const router::params& p) -> net::awaitable<response> {
              const std::string rel = p.at("a") + "/" + p.at("b");
              const std::filesystem::path candidate = root / rel;
              std::error_code ec;
              const auto resolved = std::filesystem::weakly_canonical(candidate, ec);
              const bool safe = !ec && (rel.find("..") == std::string::npos) &&
                                std::string_view{resolved.string()}.starts_with(root.string());
              if (safe && std::filesystem::is_regular_file(candidate)) {
                  co_return file_response(candidate, "/" + rel, origin);
              }
              const auto index = root / "index.html";
              if (std::filesystem::is_regular_file(index)) {
                  co_return file_response(index, "/" + rel, origin);
              }
              co_return make_problem(http::status::not_found, "Not Found");
          });
}

} // namespace ether::http
