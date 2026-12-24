#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace ether::sync {

// One parsed feed entry. `guid` is the identity the server dedupes on:
// the rss guid / atom id, falling back to the link. `summary` keeps the
// raw HTML the feed supplied — sanitized at render, never trusted.
struct feed_entry {
    std::string guid;
    std::string title;
    std::string link;
    std::string author;
    std::string summary;
    std::string published; // RFC822 or ISO8601, exactly as written
};

struct parsed_feed {
    std::string title; // channel/feed title ('' when absent)
    std::vector<feed_entry> items;
    std::string error; // human-readable reason when the document is no feed
};

// Parses an RSS 2.0 or Atom document (namespace prefixes ignored, CDATA and
// entities handled by the XML parser). Pure, so tests feed it fixtures;
// the networked wrapper lives in repo_feeds.
parsed_feed parse_feed(std::string_view xml);

// RFC822 ("Mon, 02 Jan 2006 15:04:05 -0700", named zones included) and
// ISO8601 ("2006-01-02T15:04:05Z", ±hh:mm offsets) to epoch seconds; 0 when
// unparseable — items with no usable date simply have none.
long long parse_feed_time(std::string_view text);

} // namespace ether::sync
