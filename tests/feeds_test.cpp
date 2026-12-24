// Fixtures for the feed parser: the RSS 2.0 and Atom spellings real feeds
// emit — CDATA-wrapped HTML, namespace-prefixed extras, missing dates — plus
// the two date dialects' corner cases. Pure: the networked side lives in the
// e2e suites.

#include <catch2/catch_test_macros.hpp>

#include <ether/sync/feeds_parse.hpp>

#include <string>

using ether::sync::parse_feed;
using ether::sync::parse_feed_time;

TEST_CASE("rss 2.0 items parse with guids, cdata html and dc:creator") {
    const auto feed = parse_feed(R"(<?xml version="1.0" encoding="UTF-8"?>
<rss version="2.0" xmlns:dc="http://purl.org/dc/elements/1.1/" xmlns:content="http://purl.org/rss/1.0/modules/content/">
  <channel>
    <title>  The Daily Grind  </title>
    <item>
      <title><![CDATA[Pipes &amp; Coffee]]></title>
      <link>https://example.org/posts/pipes</link>
      <guid isPermaLink="false">urn:grind:41</guid>
      <dc:creator>ada</dc:creator>
      <pubDate>Mon, 02 Jan 2006 15:04:05 -0700</pubDate>
      <description><![CDATA[<p>a <b>bold</b> morning</p>]]></description>
      <content:encoded><![CDATA[<p>full <em>story</em></p>]]></content:encoded>
    </item>
    <item>
      <title>Second</title>
      <link>https://example.org/posts/second</link>
    </item>
  </channel>
</rss>)");
    REQUIRE(feed.error.empty());
    CHECK(feed.title == "The Daily Grind");
    REQUIRE(feed.items.size() == 2);
    const auto& first = feed.items[0];
    CHECK(first.guid == "urn:grind:41");
    CHECK(first.title == "Pipes &amp; Coffee");
    CHECK(first.link == "https://example.org/posts/pipes");
    CHECK(first.author == "ada");
    // content:encoded outranks description as the fuller body.
    CHECK(first.summary == "<p>full <em>story</em></p>");
    CHECK(parse_feed_time(first.published) == 1136239445); // 15:04:05-0700 = 22:04:05Z
    // The guid-less second item falls back to its link as identity.
    CHECK(feed.items[1].guid == "https://example.org/posts/second");
}

TEST_CASE("atom entries take href links, nested authors and ISO dates") {
    const auto feed = parse_feed(R"(<?xml version="1.0" encoding="utf-8"?>
<feed xmlns="http://www.w3.org/2005/Atom">
  <title>Notes from the lab</title>
  <entry>
    <id>tag:lab,2026:12</id>
    <title>Encodings</title>
    <link rel="alternate" type="text/html" href="https://lab.example/12"/>
    <link rel="self" href="https://lab.example/12.xml"/>
    <author><name>grace</name></author>
    <updated>2026-01-02T03:04:05Z</updated>
    <published>2026-01-02T03:04:05Z</published>
    <content type="html">&lt;p&gt;write &amp;amp; run&lt;/p&gt;</content>
  </entry>
</feed>)");
    REQUIRE(feed.error.empty());
    CHECK(feed.title == "Notes from the lab");
    REQUIRE(feed.items.size() == 1);
    const auto& entry = feed.items[0];
    CHECK(entry.guid == "tag:lab,2026:12");
    CHECK(entry.link == "https://lab.example/12"); // rel=alternate, not self
    CHECK(entry.author == "grace");
    CHECK(entry.summary == "<p>write &amp; run</p>");
    CHECK(parse_feed_time(entry.published) == 1767323045); // 2026-01-02T03:04:05Z
    CHECK(entry.title == "Encodings");
}

TEST_CASE("non-feed and broken documents are refused with a reason") {
    CHECK(parse_feed("<html><body>nope</body></html>").error ==
          "the document is neither RSS nor Atom");
    CHECK(parse_feed("<rss><channel><title>x</title></channel></rss>")
              .error.empty()); // a channel with no items is a legal empty feed
    CHECK(parse_feed("<<not xml>").error == "the document is not well-formed XML");
    CHECK(parse_feed("<?xml version=\"1.0\"?><rss version=\"2.0\"></rss>").error ==
          "the rss document has no channel");
    CHECK(parse_feed("").error == "the document is not well-formed XML");
}

TEST_CASE("feed dates parse in both dialects and refuse garbage") {
    // RFC822 variants: named zones and no-weekday spellings.
    CHECK(parse_feed_time("Tue, 10 Jun 2003 04:00:00 GMT") == 1055217600);
    CHECK(parse_feed_time("10 Jun 2003 04:00:00 PDT") == 1055242800); // UTC 11:00
    CHECK(parse_feed_time("Mon, 02 Jan 2006 15:04:05 +0200") == 1136207045);
    // ISO8601: Z, offsets, fractional seconds, space separator.
    CHECK(parse_feed_time("2026-01-02T03:04:05Z") == 1767323045);
    CHECK(parse_feed_time("2026-01-02T05:04:05+02:00") == 1767323045);
    CHECK(parse_feed_time("2026-01-02T03:04:05.250Z") == 1767323045);
    CHECK(parse_feed_time("2026-01-02 03:04:05Z") == 1767323045);
    // Anything else is no date at all.
    CHECK(parse_feed_time("") == 0);
    CHECK(parse_feed_time("not a date") == 0);
    CHECK(parse_feed_time("2026-13-40T99:99:99Z") == 0);
}
