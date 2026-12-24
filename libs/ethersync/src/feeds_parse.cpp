#include "ether/sync/feeds_parse.hpp"

#include <pugixml.hpp>

#include <charconv>
#include <ctime>
#include <initializer_list>
#include <optional>
#include <utility>

namespace ether::sync {

namespace {

std::string_view local_name(const char* name) {
    const std::string_view n = name != nullptr ? name : "";
    const auto colon = n.rfind(':');
    return colon == std::string_view::npos ? n : n.substr(colon + 1);
}

std::string trim(std::string_view text) {
    const auto begin = text.find_first_not_of(" \t\r\n");
    if (begin == std::string_view::npos) {
        return "";
    }
    const auto end = text.find_last_not_of(" \t\r\n");
    return std::string{text.substr(begin, end - begin + 1)};
}

// First child element whose local name matches, whatever prefix it carries
// (dc:creator, content:encoded, ...).
pugi::xml_node child(const pugi::xml_node& parent, std::string_view local) {
    for (const auto& node : parent.children()) {
        if (local_name(node.name()) == local) {
            return node;
        }
    }
    return {};
}

std::string child_text(const pugi::xml_node& parent, std::string_view local) {
    return trim(child(parent, local).text().as_string());
}

// First non-empty child text across candidate local names.
std::string first_non_empty(const pugi::xml_node& parent,
                            std::initializer_list<std::string_view> names) {
    for (const auto& name : names) {
        if (std::string text = child_text(parent, name); !text.empty()) {
            return text;
        }
    }
    return "";
}

// Atom puts the URL in an href attribute; rel=alternate wins, then the first
// link with an href at all. Children are matched by local name — real feeds
// write atom:link as often as link.
std::string atom_link(const pugi::xml_node& entry) {
    std::string fallback;
    for (const auto& link : entry.children()) {
        if (local_name(link.name()) != "link") {
            continue;
        }
        const std::string href = trim(link.attribute("href").as_string());
        if (href.empty()) {
            continue;
        }
        const std::string_view rel = link.attribute("rel").as_string("alternate");
        if (rel == "alternate") {
            return href;
        }
        if (fallback.empty()) {
            fallback = href;
        }
    }
    return fallback;
}

std::string feed_author(const pugi::xml_node& item, bool atom) {
    if (atom) {
        if (const auto author = child(item, "author"); author) {
            if (std::string name = child_text(author, "name"); !name.empty()) {
                return name;
            }
        }
    }
    return first_non_empty(item, {"creator", "author"}); // dc:creator covers RSS too
}

int digits(std::string_view text, size_t pos, size_t len) {
    int value = 0;
    const auto [p, ec] = std::from_chars(text.data() + pos, text.data() + pos + len, value);
    return ec == std::errc{} ? value : -1;
}

// ISO8601: 2006-01-02T15:04:05 then Z or ±hh[:mm].
std::optional<long long> parse_iso(std::string_view s) {
    if (s.size() < 19 || s[4] != '-' || s[7] != '-' || (s[10] != 'T' && s[10] != ' ') ||
        s[13] != ':' || s[16] != ':') {
        return std::nullopt;
    }
    std::tm tm{};
    tm.tm_year = digits(s, 0, 4) - 1900;
    tm.tm_mon = digits(s, 5, 2) - 1;
    tm.tm_mday = digits(s, 8, 2);
    tm.tm_hour = digits(s, 11, 2);
    tm.tm_min = digits(s, 14, 2);
    tm.tm_sec = digits(s, 17, 2);
    // Range checks: timegm would happily normalize 2026-13-40T99:99:99 into
    // some faraway date instead of refusing it.
    if (tm.tm_year < 0 || tm.tm_mon < 0 || tm.tm_mon > 11 || tm.tm_mday < 1 || tm.tm_mday > 31 ||
        tm.tm_hour < 0 || tm.tm_hour > 23 || tm.tm_min < 0 || tm.tm_min > 59 || tm.tm_sec < 0 ||
        tm.tm_sec > 60) {
        return std::nullopt;
    }
    long offset_seconds = 0;
    size_t zone_at = 19;
    if (s.size() > zone_at && s[zone_at] == '.') { // skip fractional seconds
        const auto next = s.find_first_of("Zz+-", zone_at + 1);
        zone_at = next == std::string_view::npos ? s.size() : next;
    }
    if (s.size() > zone_at && s[zone_at] != 'Z' && s[zone_at] != 'z') {
        const bool negative = s[zone_at] == '-';
        if (s[zone_at] != '+' && !negative) {
            return std::nullopt;
        }
        const int hours = digits(s, zone_at + 1, 2);
        int minutes = 0;
        if (s.size() >= zone_at + 6 && s[zone_at + 3] == ':') {
            minutes = digits(s, zone_at + 4, 2);
        } else if (s.size() >= zone_at + 5) {
            minutes = digits(s, zone_at + 3, 2);
        }
        if (hours < 0 || minutes < 0) {
            return std::nullopt;
        }
        offset_seconds = (hours * 3600 + minutes * 60) * (negative ? -1 : 1);
    }
    return timegm(&tm) - offset_seconds;
}

constexpr std::pair<std::string_view, int> kMonths[] = {
    {"Jan", 0}, {"Feb", 1}, {"Mar", 2}, {"Apr", 3}, {"May", 4},  {"Jun", 5},
    {"Jul", 6}, {"Aug", 7}, {"Sep", 8}, {"Oct", 9}, {"Nov", 10}, {"Dec", 11}};

constexpr std::pair<std::string_view, long> kZones[] = {
    {"GMT", 0},         {"UT", 0},          {"UTC", 0},         {"Z", 0},
    {"EST", -5 * 3600}, {"EDT", -4 * 3600}, {"CST", -6 * 3600}, {"CDT", -5 * 3600},
    {"MST", -7 * 3600}, {"MDT", -6 * 3600}, {"PST", -8 * 3600}, {"PDT", -7 * 3600}};

// RFC822: [Www,] dd Mon yyyy hh:mm[:ss] zone.
std::optional<long long> parse_rfc822(std::string_view s) {
    if (const auto comma = s.find(','); comma != std::string_view::npos) {
        s = s.substr(comma + 1);
    }
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) {
        s.remove_prefix(1);
    }
    // "10 Jun 2003 04:00:00 GMT": dd [0,2), space, Mon [3,6), space,
    // yyyy [7,11), space, hh [12,14), ':' [14], mm [15,17), then optional
    // ':' ss [18,20) and the zone.
    if (s.size() < 18 || s[2] != ' ' || s[6] != ' ' || s[14] != ':') {
        return std::nullopt;
    }
    std::tm tm{};
    tm.tm_mday = digits(s, 0, 2);
    const std::string_view month = s.substr(3, 3);
    tm.tm_year = digits(s, 7, 4) - 1900;
    tm.tm_hour = digits(s, 12, 2);
    tm.tm_min = digits(s, 15, 2);
    const bool has_seconds = s.size() >= 20 && s[17] == ':';
    tm.tm_sec = has_seconds ? digits(s, 18, 2) : 0;
    if (tm.tm_mday < 1 || tm.tm_mday > 31 || tm.tm_year < 0 || tm.tm_hour < 0 || tm.tm_hour > 23 ||
        tm.tm_min < 0 || tm.tm_min > 59 || tm.tm_sec < 0 || tm.tm_sec > 60) {
        return std::nullopt;
    }
    bool month_known = false;
    for (const auto& [name, index] : kMonths) {
        if (month == name) {
            tm.tm_mon = index;
            month_known = true;
            break;
        }
    }
    if (!month_known) {
        return std::nullopt;
    }
    const size_t zone_at = has_seconds ? 21 : 18;
    if (s.size() <= zone_at) {
        return timegm(&tm);
    }
    const std::string_view zone = s.substr(zone_at);
    long offset_seconds = 0;
    if (!zone.empty() && (zone[0] == '+' || zone[0] == '-')) {
        const int hours = digits(zone, 1, 2);
        const int minutes = zone.size() >= 5 ? digits(zone, 3, 2) : 0;
        if (hours < 0 || minutes < 0) {
            return std::nullopt;
        }
        offset_seconds = (hours * 3600 + minutes * 60) * (zone[0] == '-' ? -1 : 1);
    } else {
        for (const auto& [name, seconds] : kZones) {
            if (zone.substr(0, name.size()) == name) {
                offset_seconds = seconds;
                break;
            }
        }
    }
    return timegm(&tm) - offset_seconds;
}

} // namespace

parsed_feed parse_feed(std::string_view xml) {
    parsed_feed out;
    pugi::xml_document doc;
    if (const auto result = doc.load_buffer(xml.data(), xml.size()); !result) {
        out.error = "the document is not well-formed XML";
        return out;
    }
    const auto root = doc.document_element();
    const std::string_view kind = local_name(root.name());
    const bool rss = kind == "rss";
    if (!rss && kind != "feed") {
        out.error = "the document is neither RSS nor Atom";
        return out;
    }
    // RSS nests everything in <channel>; Atom works on the root element.
    const auto channel = rss ? child(root, "channel") : root;
    if (channel.empty()) {
        out.error = rss ? "the rss document has no channel" : "the feed element is empty";
        return out;
    }
    out.title = child_text(channel, "title");
    const std::string_view item_tag = rss ? "item" : "entry";
    for (const auto& node : channel.children()) {
        if (local_name(node.name()) != item_tag) {
            continue;
        }
        feed_entry entry;
        entry.title = child_text(node, "title");
        entry.link = rss ? child_text(node, "link") : atom_link(node);
        entry.guid = first_non_empty(node, {rss ? "guid" : "id"});
        if (entry.guid.empty()) {
            entry.guid = entry.link;
        }
        entry.author = feed_author(node, !rss);
        entry.summary = first_non_empty(node, {rss ? "encoded" : "content", //
                                               rss ? "description" : "summary"});
        entry.published = first_non_empty(node, {rss ? "pubDate" : "published", //
                                                 rss ? "date" : "updated"});
        // An entry with neither identity nor title is noise (nav links,
        // ads) — skip it rather than dedupe everything into one row.
        if (!entry.guid.empty() || !entry.title.empty()) {
            out.items.push_back(std::move(entry));
        }
    }
    return out;
}

long long parse_feed_time(std::string_view text) {
    const std::string s = trim(text);
    if (s.empty()) {
        return 0;
    }
    if (const auto iso = parse_iso(s); iso.has_value()) {
        return *iso;
    }
    if (const auto rfc = parse_rfc822(s); rfc.has_value()) {
        return *rfc;
    }
    return 0;
}

} // namespace ether::sync
