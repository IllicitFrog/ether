-- The search queries compute similarity(lower(name)), which the existing gin
-- index on the raw name column cannot serve; this trigram index covers the
-- lowered form they actually rank on.
CREATE INDEX IF NOT EXISTS nodes_name_lower_trgm ON nodes USING gist (lower(name) gist_trgm_ops);
