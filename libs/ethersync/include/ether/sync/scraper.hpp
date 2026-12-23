#pragma once

#include <boost/asio/awaitable.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <cstddef>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ether::sync {

namespace net = boost::asio;

// What `scrape_recipe` extracted from a page (schema.org Recipe JSON-LD,
// which the popular recipe sites embed).
struct scraped_recipe {
    std::string title;
    std::vector<std::string> ingredients;
    std::vector<std::string> steps;
    std::vector<std::string> tags;
    std::string servings;
    std::vector<std::string> image_urls;                        // hero first; capped at 8
    std::vector<std::pair<std::string, std::string>> nutrition; // label -> value
    int prep_minutes{0};
    int cook_minutes{0};
    bool found{false};
    std::string error; // human-readable reason when found == false
};

// Parses Recipe JSON-LD out of an HTML document. Pure, so tests can feed it
// fixtures; scrape_recipe is the networked wrapper.
scraped_recipe parse_recipe_json_ld(std::string_view html);

// Smallest short side accepted for a re-hosted recipe picture: filters the
// 1x1 lazy-load spacers and tracking pixels some pages embed.
constexpr int kMinRecipeImageSide = 200;

// True when the bytes are a real, decodable picture worth re-hosting. stb
// probes jpeg/png/webp/gif/bmp; formats it cannot probe (avif) pass on a
// plain non-trivial size check.
bool usable_recipe_image(std::string_view mime, std::span<const std::byte> bytes);

// Connect order for a resolved host: public addresses only (nullopt when
// any is private), IPv4 first so a dead IPv6 route cannot stall the fetch.
std::optional<std::vector<net::ip::tcp::endpoint>>
connect_order(const std::vector<net::ip::tcp::endpoint>& resolved);

net::awaitable<scraped_recipe> scrape_recipe(std::string_view url);

// A downloaded picture (binary-safe bytes plus its content type). Recipe-site
// CDNs routinely block browser hotlinks, so the server pulls pictures itself.
struct fetched_image {
    std::string mime;
    std::string bytes;
};

net::awaitable<std::optional<fetched_image>> fetch_recipe_image(std::string_view url);

// A fetched document: 200 carries the body plus the validator headers to
// resend next round, 304 means nothing changed. mime is the content type
// with any parameters stripped (the recipe paths use it).
struct fetched_doc {
    int status{200};
    std::string mime;
    std::string body;
    std::string etag;
    std::string last_modified;
};

// Outward-only conditional GET sharing scraper's guard (public hosts only,
// per-hop re-validation, timeouts, body limit, redirect cap). A stale 304 is
// a success; anything else non-200 returns nullopt with `why` set.
net::awaitable<std::optional<fetched_doc>> fetch_doc(const std::string& url, std::string_view etag,
                                                     std::string_view last_modified,
                                                     std::string& why);

// MusicBrainz/Cover Art Archive fetch: the two hosts only, TLS verified
// against the system CA (known endpoints, unlike the best-effort scrapers),
// 1 rps process-wide per MusicBrainz's policy. `user_agent` carries the
// instance's identity + contact; non-200 returns nullopt with `why` set.
net::awaitable<std::optional<fetched_doc>> fetch_mb(const std::string& url,
                                                    std::string_view user_agent, std::string& why);

// ---- fediverse transport (ActivityPub) ------------------------------------------
// AP-Accept GET for actor/object documents (redirects followed, public hosts
// only per the shared guard). Non-2xx returns nullopt with `why` set.
net::awaitable<std::optional<fetched_doc>> fetch_activity_doc(const std::string& url,
                                                              std::string& why);
// Signed POST: NO redirect following — the HTTP Signature binds the target.
// signed_headers must carry Date, Digest and Signature (pre-built by the
// caller over the exact body); Content-Type is set here.
net::awaitable<std::optional<fetched_doc>>
post_signed_activity(const std::string& url,
                     const std::map<std::string, std::string>& signed_headers,
                     const std::string& body, std::string& why);
// Streaming media GET: mime is set before the first slice; sink returns false
// to abort. Slices are bounded by the transport cap; the per-user cache cap
// is the sink's job.
net::awaitable<bool>
fetch_media_stream(const std::string& url, std::string& mime,
                   const std::function<net::awaitable<bool>(std::span<const std::byte>)>& sink,
                   std::string& why);
// Tests only: let the SSRF guard accept loopback targets.
void set_guard_allow_loopback(bool allowed);

} // namespace ether::sync
