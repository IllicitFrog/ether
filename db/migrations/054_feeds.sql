-- Feeds: the rss space kind. Editors subscribe a space to RSS/Atom URLs; the
-- server fetches outward (scraper's SSRF guard applies), parses, and stores
-- items. Items are deduped per feed by the entry id (rss guid / atom id, the
-- link as fallback), and reads are per user like space_notify: absence of a
-- feed_reads row means unread.
CREATE TABLE feeds (
  id uuid PRIMARY KEY DEFAULT gen_random_uuid(),
  space_id uuid NOT NULL REFERENCES spaces (id) ON DELETE CASCADE,
  url text NOT NULL CHECK (length(url) <= 2000),
  title text NOT NULL DEFAULT '',
  -- Conditional-GET bookkeeping and the last fetch's failure, so the page can
  -- say "this feed is broken since…" instead of silently going stale.
  etag text NOT NULL DEFAULT '',
  last_modified text NOT NULL DEFAULT '',
  last_error text NOT NULL DEFAULT '',
  next_fetch_at timestamptz NOT NULL DEFAULT to_timestamp(0),
  last_fetched_at timestamptz,
  created_by uuid REFERENCES users (id) ON DELETE SET NULL,
  created_at timestamptz NOT NULL DEFAULT now(),
  UNIQUE (space_id, url)
);
CREATE INDEX feeds_space_idx ON feeds (space_id);

CREATE TABLE feed_items (
  id uuid PRIMARY KEY DEFAULT gen_random_uuid(),
  feed_id uuid NOT NULL REFERENCES feeds (id) ON DELETE CASCADE,
  guid text NOT NULL CHECK (guid <> '' AND length(guid) <= 2000),
  title text NOT NULL DEFAULT '' CHECK (length(title) <= 500),
  link text NOT NULL DEFAULT '' CHECK (length(link) <= 2000),
  author text NOT NULL DEFAULT '' CHECK (length(author) <= 200),
  -- Raw HTML from the feed: sanitized at render (DOMPurify, board rules).
  summary text NOT NULL DEFAULT '' CHECK (length(summary) <= 20000),
  published_at timestamptz,
  created_at timestamptz NOT NULL DEFAULT now(),
  UNIQUE (feed_id, guid)
);
CREATE INDEX feed_items_feed_idx ON feed_items (feed_id, published_at DESC);

CREATE TABLE feed_reads (
  user_id uuid NOT NULL REFERENCES users (id) ON DELETE CASCADE,
  item_id uuid NOT NULL REFERENCES feed_items (id) ON DELETE CASCADE,
  read_at timestamptz NOT NULL DEFAULT now(),
  PRIMARY KEY (user_id, item_id)
);
