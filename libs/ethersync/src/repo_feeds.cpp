// Rss space domain: feeds subscribe a space to RSS/Atom URLs; the server
// fetches outward through scraper's guard (public hosts only, conditional
// GET), parses with feeds_parse, and stores items deduped by entry id.
// Fetch failures are feed state (last_error), not exceptions — a broken feed
// must be visible on the page, not invisible in the logs. Reads are per user
// (feed_reads), like space_notify.
#include "ether/sync/feeds_parse.hpp"
#include "ether/sync/repo.hpp"
#include "ether/sync/scraper.hpp"
#include "repo_shared.hpp"

#include <ether/http/problem.hpp>

#include <boost/json.hpp>

#include <string>
#include <string_view>
#include <vector>

namespace ether::sync {

namespace auth = ether::auth;
namespace db = ether::db;
namespace http = ether::http;
namespace json = boost::json;

namespace {

// Newest items kept per feed; older ones are deleted and their read marks
// cascade away with them.
constexpr std::size_t kMaxItemsPerFeed = 500;
constexpr int kFetchesPerPass = 20;

constexpr const char* kFeedColumns =
    "id::text, url, title, last_error, COALESCE(last_fetched_at::text, '')";

constexpr const char* kItemColumns =
    "fi.id::text, fi.feed_id::text, COALESCE(f.title, ''), fi.title, fi.link, fi.author, "
    "fi.summary, COALESCE(fi.published_at::text, ''), EXISTS (SELECT 1 FROM feed_reads r "
    "WHERE r.item_id = fi.id AND r.user_id = $3::uuid)::int::text";

feed parse_feed_row(const db::row& row, bool can_edit) {
    return feed{.id = *row.cells[0],
                .url = *row.cells[1],
                .title = *row.cells[2],
                .last_error = *row.cells[3],
                .last_fetched_at = *row.cells[4],
                .can_edit = can_edit};
}

feed_item parse_item_row(const db::row& row) {
    return feed_item{.id = *row.cells[0],
                     .feed_id = *row.cells[1],
                     .feed_title = *row.cells[2],
                     .title = *row.cells[3],
                     .link = *row.cells[4],
                     .author = *row.cells[5],
                     .summary = *row.cells[6],
                     .published_at = *row.cells[7],
                     .read = *row.cells[8] == "1"};
}

net::awaitable<void> require_role(db::pool& pool, const auth::user& actor, std::string_view sid,
                                  access_role minimum) {
    if ((co_await role_on_space(pool, actor, sid)) < minimum) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
}

// Feeds carry CHECK caps per column; a chatty feed must not fail its whole
// merge because one entry has an essay for a title — clip instead.
std::string clip(std::string_view text, std::size_t limit) {
    return std::string{text.substr(0, limit)};
}

net::awaitable<void> finish_fetch(db::pool& pool, const std::string& feed_id, int poll_minutes,
                                  const std::string& error, const std::string& etag,
                                  const std::string& last_modified) {
    co_await pool.query(
        "UPDATE feeds SET last_error = $2, etag = $3, last_modified = $4, "
        "last_fetched_at = now(), next_fetch_at = now() + ($5::int * interval '1 minute') "
        "WHERE id = $1::uuid",
        {feed_id, error, etag, last_modified, std::to_string(poll_minutes)});
}

// Fetch, parse, merge, schedule — one feed, one round. The feed row must be
// (id::text, url, etag, last_modified, title).
net::awaitable<void> fetch_one(db::pool& pool, const db::row& row, int poll_minutes) {
    const std::string feed_id = *row.cells[0];
    const std::string url = *row.cells[1];
    std::string etag = row.cells[2].value_or("");
    std::string last_modified = row.cells[3].value_or("");

    std::string why = "could not reach the site";
    auto doc = co_await fetch_doc(url, etag, last_modified, why);
    if (!doc.has_value()) {
        co_return co_await finish_fetch(pool, feed_id, poll_minutes, why, etag, last_modified);
    }
    // Store exactly what the site last sent: keeping a stale validator whose
    // ETag disappeared would send If-None-Match forever.
    etag = std::move(doc->etag);
    last_modified = std::move(doc->last_modified);
    if (doc->status == 304) {
        co_return co_await finish_fetch(pool, feed_id, poll_minutes, "", etag, last_modified);
    }
    const parsed_feed parsed = parse_feed(doc->body);
    if (!parsed.error.empty()) {
        co_return co_await finish_fetch(pool, feed_id, poll_minutes, parsed.error, etag,
                                        last_modified);
    }
    json::array entries;
    for (const auto& item : parsed.items) {
        entries.push_back(json::object{
            {"guid", clip(item.guid.empty() ? item.title : item.guid, 2000)},
            {"title", clip(item.title, 500)},
            // Feed links render as hrefs and come from an arbitrary remote
            // document: only http(s) URLs are ever stored.
            {"link", item.link.starts_with("http://") || item.link.starts_with("https://")
                         ? clip(item.link, 2000)
                         : std::string{}},
            {"author", clip(item.author, 200)},
            {"summary", clip(item.summary, 20000)},
            {"epoch", std::to_string(parse_feed_time(item.published))},
        });
    }
    co_await pool.with_transaction([&](db::session& tx) -> net::awaitable<void> {
        co_await tx.query(
            "INSERT INTO feed_items (feed_id, guid, title, link, author, summary, "
            "published_at) SELECT $1::uuid, e->>'guid', e->>'title', e->>'link', "
            "e->>'author', e->>'summary', CASE WHEN e->>'epoch' <> '0' THEN "
            "to_timestamp((e->>'epoch')::double precision) END "
            "FROM jsonb_array_elements($2::jsonb) e "
            "ON CONFLICT (feed_id, guid) DO UPDATE SET title = EXCLUDED.title, "
            "link = EXCLUDED.link, author = EXCLUDED.author, summary = EXCLUDED.summary, "
            "published_at = EXCLUDED.published_at",
            {feed_id, json::serialize(entries)});
        co_await tx.query(
            "DELETE FROM feed_items WHERE feed_id = $1::uuid AND id IN (SELECT id FROM "
            "feed_items WHERE feed_id = $1::uuid ORDER BY published_at DESC NULLS LAST, "
            "created_at DESC OFFSET $2)",
            {feed_id, std::to_string(kMaxItemsPerFeed)});
        co_await tx.query(
            "UPDATE feeds SET title = CASE WHEN $2 = '' THEN title ELSE $2 END, "
            "last_error = '', etag = $3, last_modified = $4, last_fetched_at = now(), "
            "next_fetch_at = now() + ($5::int * interval '1 minute') WHERE id = $1::uuid",
            {feed_id, parsed.title, etag, last_modified, std::to_string(poll_minutes)});
    });
}

// (id::text, url, etag, last_modified, title) loader shared by the mutating
// entry points.
net::awaitable<db::row> load_feed(db::pool& pool, std::string_view sid, std::string_view fid) {
    require_uuid(fid);
    auto rows = co_await pool.query(
        std::string{"SELECT f.id::text, f.url, f.etag, f.last_modified, f.title FROM feeds f "
                    "WHERE f.id = $1::uuid AND f.space_id = $2::uuid"},
        {std::string{fid}, std::string{sid}});
    if (rows.rows.empty()) {
        throw http::http_error{http::status::not_found, "Feed not found"};
    }
    co_return rows.rows[0];
}

} // namespace

net::awaitable<feed> add_feed(db::pool& pool, const auth::user& actor, std::string_view sid,
                              std::string_view url) {
    co_await require_role(pool, actor, sid, access_role::editor);
    const std::string url_text{url};
    if (url_text.empty() || url_text.size() > 2000) {
        throw http::http_error{http::status::bad_request, "Invalid feed url",
                               "the url must be 1..2000 characters"};
    }
    if (!url_text.starts_with("http://") && !url_text.starts_with("https://")) {
        throw http::http_error{http::status::bad_request, "Invalid feed url",
                               "feed urls are http or https"};
    }
    db::result inserted;
    try {
        inserted = co_await pool.query(std::string{"INSERT INTO feeds (space_id, url, created_by) "
                                                   "VALUES ($1::uuid, $2, $3::uuid) RETURNING "} +
                                           kFeedColumns,
                                       {std::string{sid}, url_text, actor.id});
    } catch (const db::error& err) {
        if (err.sqlstate() == "23505") {
            throw http::http_error{http::status::conflict, "Already subscribed",
                                   "that url is already a feed of this space"};
        }
        throw;
    }
    // Fetch right away so the page has something to show; a failure leaves
    // the feed in place with last_error set — the add still stands.
    const auto settings = co_await read_settings(pool);
    co_await fetch_one(pool, co_await load_feed(pool, sid, *inserted.rows[0].cells[0]),
                       settings.feed_poll_minutes);
    auto rows = co_await pool.query(std::string{"SELECT "} + kFeedColumns +
                                        " FROM feeds WHERE id = $1::uuid",
                                    {*inserted.rows[0].cells[0]});
    co_return parse_feed_row(rows.rows[0], true);
}

net::awaitable<feed_listing> list_feeds(db::pool& pool, const auth::user& actor,
                                        std::string_view sid) {
    const access_role role = co_await role_on_space(pool, actor, sid);
    if (role < access_role::viewer) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    auto rows = co_await pool.query(std::string{"SELECT "} + kFeedColumns +
                                        " FROM feeds WHERE space_id = $1::uuid ORDER BY created_at",
                                    {std::string{sid}});
    feed_listing out;
    out.can_edit = role >= access_role::editor;
    out.feeds.reserve(rows.rows.size());
    for (const auto& row : rows.rows) {
        out.feeds.push_back(parse_feed_row(row, out.can_edit));
    }
    co_return out;
}

net::awaitable<void> remove_feed(db::pool& pool, const auth::user& actor, std::string_view sid,
                                 std::string_view fid) {
    co_await require_role(pool, actor, sid, access_role::editor);
    const auto gone =
        co_await pool.query("DELETE FROM feeds WHERE id = $1::uuid AND space_id = $2::uuid",
                            {std::string{fid}, std::string{sid}});
    if (gone.affected == 0) {
        throw http::http_error{http::status::not_found, "Feed not found"};
    }
}

net::awaitable<feed> refresh_feed(db::pool& pool, const auth::user& actor, std::string_view sid,
                                  std::string_view fid) {
    co_await require_role(pool, actor, sid, access_role::editor);
    const auto settings = co_await read_settings(pool);
    co_await fetch_one(pool, co_await load_feed(pool, sid, fid), settings.feed_poll_minutes);
    auto rows = co_await pool.query(std::string{"SELECT "} + kFeedColumns +
                                        " FROM feeds WHERE id = $1::uuid",
                                    {std::string{fid}});
    co_return parse_feed_row(rows.rows[0], true);
}

net::awaitable<std::vector<feed_item>> list_feed_items(db::pool& pool, const auth::user& actor,
                                                       std::string_view sid,
                                                       std::string_view before) {
    co_await require_role(pool, actor, sid, access_role::viewer);
    // The cursor is the previous page's oldest published_at; NULL page one.
    auto rows = co_await pool.query(
        std::string{"SELECT "} + kItemColumns +
            " FROM feed_items fi JOIN feeds f ON f.id = fi.feed_id "
            "WHERE f.space_id = $1::uuid AND ($2::timestamptz IS NULL OR fi.published_at < "
            "$2::timestamptz) "
            "ORDER BY fi.published_at DESC NULLS LAST, fi.created_at DESC LIMIT 100",
        {std::string{sid},
         before.empty() ? std::optional<std::string>{}
                        : std::optional<std::string>{std::string{before}},
         actor.id});
    std::vector<feed_item> out;
    out.reserve(rows.rows.size());
    for (const auto& row : rows.rows) {
        out.push_back(parse_item_row(row));
    }
    co_return out;
}

net::awaitable<void> mark_feed_item_read(db::pool& pool, const auth::user& actor,
                                         std::string_view sid, std::string_view iid, bool read) {
    co_await require_role(pool, actor, sid, access_role::viewer);
    if (read) {
        // Verify the item first: ON CONFLICT DO NOTHING would also swallow a
        // bogus item id and turn it into a silent 204, while the unread path
        // below 404s the same request.
        const auto known =
            co_await pool.query("SELECT 1 FROM feed_items fi JOIN feeds f ON f.id = fi.feed_id "
                                "WHERE fi.id = $1::uuid AND f.space_id = $2::uuid",
                                {std::string{iid}, std::string{sid}});
        if (known.rows.empty()) {
            throw http::http_error{http::status::not_found, "Feed item not found"};
        }
        co_await pool.query("INSERT INTO feed_reads (user_id, item_id) VALUES ($1::uuid, $2::uuid) "
                            "ON CONFLICT (user_id, item_id) DO NOTHING",
                            {actor.id, std::string{iid}});
        co_return;
    }
    const auto gone = co_await pool.query(
        "DELETE FROM feed_reads r USING feed_items fi JOIN feeds f ON f.id = fi.feed_id "
        "WHERE r.item_id = fi.id AND r.user_id = $1::uuid AND fi.id = $2::uuid "
        "AND f.space_id = $3::uuid",
        {actor.id, std::string{iid}, std::string{sid}});
    if (gone.affected == 0) {
        throw http::http_error{http::status::not_found, "Feed item not found"};
    }
}

net::awaitable<void> mark_all_feed_items_read(db::pool& pool, const auth::user& actor,
                                              std::string_view sid) {
    co_await require_role(pool, actor, sid, access_role::viewer);
    co_await pool.query(
        "INSERT INTO feed_reads (user_id, item_id) "
        "SELECT $1::uuid, fi.id FROM feed_items fi JOIN feeds f ON f.id = fi.feed_id "
        "WHERE f.space_id = $2::uuid ON CONFLICT (user_id, item_id) DO NOTHING",
        {actor.id, std::string{sid}});
}

net::awaitable<int> fetch_due_feeds(db::pool& pool) {
    const auto settings = co_await read_settings(pool);
    auto rows = co_await pool.query(
        std::string{"SELECT f.id::text, f.url, f.etag, f.last_modified, f.title FROM feeds f "
                    "JOIN spaces s ON s.id = f.space_id AND s.deleted_at IS NULL "
                    "WHERE f.next_fetch_at <= now() ORDER BY f.next_fetch_at LIMIT "} +
            std::to_string(kFetchesPerPass),
        {});
    int processed = 0;
    for (const auto& row : rows.rows) {
        std::string failure;
        try {
            co_await fetch_one(pool, row, settings.feed_poll_minutes);
        } catch (const std::exception& err) {
            // fetch_one records fetch and parse trouble itself; getting here
            // means the database side failed — schedule a retry and move on
            // so one dead feed cannot starve the rest of the pass.
            failure = std::string{"fetch failed: "} + err.what();
        }
        if (!failure.empty()) {
            try {
                co_await finish_fetch(pool, *row.cells[0], settings.feed_poll_minutes, failure, "",
                                      "");
            } catch (const std::exception&) {
            }
        }
        ++processed;
    }
    co_return processed;
}

} // namespace ether::sync
