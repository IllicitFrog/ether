-- Gallery tags: per-photo labels living on the commit-time metadata row, so
-- a photo keeps them across re-uploads and new versions. GIN keeps tag
-- filters and the distinct-with-counts list index-backed.
ALTER TABLE photo_meta ADD COLUMN tags text[] NOT NULL DEFAULT '{}';
CREATE INDEX photo_meta_tags_idx ON photo_meta USING gin (tags);
