#include "ether/http/static.hpp"

#include "ether/http/problem.hpp"

#include <boost/url.hpp>
#include <filesystem>
#include <format>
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
        {".xml", "application/xml"},
    };
    const auto it = kTypes.find(path.extension().string());
    return it != kTypes.end() ? it->second : "application/octet-stream";
}

void apply_security_headers(response& res, const std::string& frame_origin, bool frameable = false,
                            bool style_inline = false) {
    // The embedded office editor (when configured) is the one deliberate
    // exception to the single-origin policy: its page runs in a frame and
    // is bootstrapped by a cross-origin form POST.
    const std::string frame = frame_origin.empty() ? "" : " " + frame_origin;
    // img-src stays open to http(s): recipe pictures may be pasted as links
    // to any image host, and <img> content can never execute. (Mixed-content
    // rules already stop https pages from pulling http images.)
    res.set(http::field::content_security_policy,
            "default-src 'self'; script-src 'self'; style-src 'self'" +
                std::string{style_inline ? " 'unsafe-inline'" : ""} +
                "; "
                "img-src 'self' data: blob: https: http:; "
                "font-src 'self'; connect-src 'self' ws: wss:; frame-ancestors " +
                std::string{frameable ? "'self'" : "'none'"} +
                "; "
                "base-uri 'none'; frame-src 'self'" +
                frame + "; form-action 'self'" + frame);
    res.set(http::field::x_content_type_options, "nosniff");
    res.set(http::field::x_frame_options, frameable ? "SAMEORIGIN" : "DENY");
    res.set(http::field::referrer_policy, "no-referrer");
    // Calls capture mic/cam/screen from the app's own origin; geolocation
    // stays off entirely.
    res.set("Permissions-Policy",
            "camera=(self), microphone=(self), display-capture=(self), geolocation=()");
}

std::optional<std::vector<std::byte>> read_file(const std::filesystem::path& path) {
    std::ifstream in{path, std::ios::binary | std::ios::ate};
    if (!in) {
        return std::nullopt;
    }
    std::vector<std::byte> out;
    const auto size = in.tellg();
    if (size > 0) {
        out.resize(static_cast<std::size_t>(size));
        in.seekg(0);
        in.read(reinterpret_cast<char*>(out.data()), size);
        out.resize(static_cast<std::size_t>(in.gcount()));
    }
    return out;
}

// Disk reads run off the event loop; the shared pool is owned by the
// handler closures and joins when the router goes away.
auto disk_reader() {
    const auto files = std::make_shared<net::thread_pool>(2);
    return [files](const std::filesystem::path& path)
               -> net::awaitable<std::optional<std::vector<std::byte>>> {
        co_return co_await net::co_spawn(
            files->get_executor(),
            [path]() -> net::awaitable<std::optional<std::vector<std::byte>>> {
                co_return read_file(path);
            },
            net::use_awaitable);
    };
}

// Resolved target must sit inside root — a plain string prefix would accept
// sibling directories that merely share the root's name (web -> web-evil).
bool inside_root(const std::filesystem::path& root, const std::filesystem::path& resolved) {
    const std::string rs = root.string();
    const std::string s = resolved.string();
    return s == rs || (s.starts_with(rs) && (rs.back() == '/' || s[rs.size()] == '/'));
}

// Quoted "size-mtime" validator: cheap to derive, and precise enough for a
// revalidation handshake (clients keep the file while it has this etag).
std::optional<std::string> etag_for(const std::filesystem::path& path) {
    std::error_code ec;
    const auto mtime = std::filesystem::last_write_time(path, ec);
    if (ec) {
        return std::nullopt;
    }
    const auto size = std::filesystem::file_size(path, ec);
    if (ec) {
        return std::nullopt;
    }
    return std::format("\"{}-{}\"", size, mtime.time_since_epoch().count());
}

// Builds the response for bytes already read (the read itself hops to the
// file pool in the handlers — etherd runs its io_context single-threaded).
// if_none_match carries the request's If-None-Match value; a match answers
// 304 (security headers kept) without the body.
response file_response(const std::filesystem::path& path, const std::string& route_prefix,
                       const std::string& frame_origin,
                       const std::optional<std::vector<std::byte>>& bytes, bool head = false,
                       bool frameable = false, bool style_inline = false,
                       std::string_view if_none_match = {}) {
    const auto etag = etag_for(path);
    const bool cacheable_assets = route_prefix.rfind("/assets/", 0) == 0;
    if (etag.has_value() && !if_none_match.empty() && if_none_match == *etag) {
        response res{http::status::not_modified, 11};
        res.set(http::field::etag, *etag);
        res.set(http::field::content_type, mime_for(path));
        // Hashed build assets are immutable; everything else revalidates.
        res.set(http::field::cache_control,
                cacheable_assets ? "public, max-age=31536000, immutable" : "no-cache");
        apply_security_headers(res, frame_origin, frameable, style_inline);
        res.prepare_payload();
        return res;
    }
    response res{http::status::ok, 11};
    res.set(http::field::content_type, mime_for(path));
    if (etag.has_value()) {
        res.set(http::field::etag, *etag);
    }
    if (cacheable_assets) {
        res.set(http::field::cache_control, "public, max-age=31536000, immutable");
    } else {
        res.set(http::field::cache_control, "no-cache");
    }
    apply_security_headers(res, frame_origin, frameable, style_inline);
    if (!bytes.has_value()) {
        // Vanished between the is_regular_file check and the open.
        throw http_error{http::status::not_found, "Not Found"};
    }
    res.body().assign(reinterpret_cast<const char*>(bytes->data()), bytes->size());
    res.prepare_payload();
    if (head) {
        // HEAD answers with the real Content-Length but no body.
        res.body().clear();
    }
    return res;
}

} // namespace

void serve_directory(router& routes, const std::filesystem::path& web_root,
                     const std::string& frame_origin) {
    // Compare against the canonical root, or relative config paths make every
    // resolved target look like an escape.
    const std::filesystem::path root = std::filesystem::weakly_canonical(web_root);
    const std::string origin = frame_origin; // captured per-route below
    const auto read = disk_reader();
    const auto serve = [&routes](const char* pattern, auto handler) {
        routes.add(http::verb::get, pattern, handler);
        routes.add(http::verb::head, pattern, handler);
    };
    serve("/",
          [root, origin, read](const request& req,
                               const router::params&) -> net::awaitable<response> {
              const auto index = root / "index.html";
              if (!std::filesystem::is_regular_file(index)) {
                  throw http_error{http::status::not_found, "No web UI installed"};
              }
              co_return file_response(index, "/", origin, co_await read(index),
                                      req.method() == http::verb::head, false, false,
                                      std::string{req["If-None-Match"]});
          });

    serve("/{a}",
          [root, origin, read](const request& req,
                               const router::params& p) -> net::awaitable<response> {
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
              if (ec || !inside_root(root, resolved) || a.find("..") != std::string::npos) {
                  co_return make_problem(http::status::bad_request, "Invalid path");
              }
              const std::string if_none_match{req["If-None-Match"]};
              if (std::filesystem::is_regular_file(candidate)) {
                  co_return file_response(candidate, "/" + a, origin, co_await read(candidate),
                                          req.method() == http::verb::head, false, false,
                                          if_none_match);
              }
              const auto index = root / "index.html";
              if (std::filesystem::is_regular_file(index)) {
                  co_return file_response(index, "/" + a, origin, co_await read(index),
                                          req.method() == http::verb::head, false, false,
                                          if_none_match); // SPA fallback
              }
              co_return make_problem(http::status::not_found, "Not Found");
          });

    serve("/{a}/{b}",
          [root, origin, read](const request& req,
                               const router::params& p) -> net::awaitable<response> {
              const std::string a = p.at("a");
              const std::string rel = a + "/" + p.at("b");
              // Same api-prefix guard as the single-segment handler above,
              // so unknown api paths get a JSON 404 instead of the SPA.
              if (a.rfind("api", 0) == 0) {
                  co_return make_problem(http::status::not_found, "Not Found");
              }
              const std::filesystem::path candidate = root / rel;
              std::error_code ec;
              const auto resolved = std::filesystem::weakly_canonical(candidate, ec);
              const bool safe =
                  !ec && (rel.find("..") == std::string::npos) && inside_root(root, resolved);
              const std::string if_none_match{req["If-None-Match"]};
              if (safe && std::filesystem::is_regular_file(candidate)) {
                  co_return file_response(candidate, "/" + rel, origin, co_await read(candidate),
                                          req.method() == http::verb::head, false, false,
                                          if_none_match);
              }
              const auto index = root / "index.html";
              if (std::filesystem::is_regular_file(index)) {
                  co_return file_response(index, "/" + rel, origin, co_await read(index),
                                          req.method() == http::verb::head, false, false,
                                          if_none_match);
              }
              co_return make_problem(http::status::not_found, "Not Found");
          });
}

void serve_subtree(router& routes, const std::string& prefix, const std::filesystem::path& root) {
    // A subtree for an embedded third-party app (the draw.io editor) rather
    // than the SPA: literal prefix (so it outranks serve_directory's /{a}
    // catch-alls by registration order — wire it BEFORE serve_directory),
    // arbitrary depth, frameable responses (the SPA embeds it in an iframe),
    // and no SPA fallback — a missing file in the subtree is a real 404.
    const std::filesystem::path canon = std::filesystem::weakly_canonical(root);
    const auto read = disk_reader();
    const auto serve = [&routes](const std::string& pattern, auto handler) {
        routes.add(http::verb::get, pattern, handler);
        routes.add(http::verb::head, pattern, handler);
    };
    const auto segs = {std::string_view{"a"}, std::string_view{"b"}, std::string_view{"c"},
                       std::string_view{"d"}, std::string_view{"e"}};
    std::string pattern = prefix;
    for (int depth = 0; depth <= static_cast<int>(segs.size()); ++depth) {
        serve(pattern,
              [canon, prefix, read, depth](const request& req,
                                           const router::params& p) -> net::awaitable<response> {
                  std::filesystem::path candidate = canon;
                  for (int i = 0; i < depth; ++i) {
                      const char name = static_cast<char>('a' + i);
                      const std::string seg = p.at(std::string{name});
                      if (seg.find("..") != std::string::npos) {
                          co_return make_problem(http::status::bad_request, "Invalid path");
                      }
                      candidate /= seg;
                  }
                  std::error_code ec;
                  const auto resolved = std::filesystem::weakly_canonical(candidate, ec);
                  if (ec || !inside_root(canon, resolved)) {
                      co_return make_problem(http::status::bad_request, "Invalid path");
                  }
                  if (!std::filesystem::is_regular_file(candidate)) {
                      // index.html answers the bare prefix (and only that).
                      const auto index = canon / "index.html";
                      if (depth != 0 || !std::filesystem::is_regular_file(index)) {
                          co_return make_problem(http::status::not_found, "Not Found");
                      }
                      candidate = index;
                  }
                  // style_inline: draw.io injects its stylesheets from
                  // script; under style-src 'self' those are blocked, which
                  // kills the whole bundle at load ("m is undefined").
                  co_return file_response(candidate, prefix, {}, co_await read(candidate),
                                          req.method() == http::verb::head, true, true,
                                          std::string{req["If-None-Match"]});
              });
        if (depth < static_cast<int>(segs.size())) {
            pattern += std::string{"/{"} + static_cast<char>('a' + depth) + "}";
        }
    }
}

void serve_file(router& routes, const std::string& url, const std::filesystem::path& path) {
    // One literal url wired before serve_directory's catch-alls; a file
    // deleted after boot answers a real 404, not index.html-as-download.
    const auto read = disk_reader();
    const auto handle = [path, url, read](const request& req,
                                          const router::params&) -> net::awaitable<response> {
        if (!std::filesystem::is_regular_file(path)) {
            co_return make_problem(http::status::not_found, "Not Found");
        }
        co_return file_response(path, url, {}, co_await read(path),
                                req.method() == http::verb::head, false, false,
                                std::string{req["If-None-Match"]});
    };
    routes.add(http::verb::get, url, handle);
    routes.add(http::verb::head, url, handle);
}

} // namespace ether::http
