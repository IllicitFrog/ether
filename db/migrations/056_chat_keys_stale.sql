-- Chat key eras must rotate on membership changes: a departing member walks
-- away holding the current era's conversation key, and an added member must
-- never receive wraps for history they were not present for. The server
-- cannot mint keys (zero knowledge), so it only raises this flag when
-- membership changes and clears it when a member writes a fresh era — the
-- signal any key-holding session needs to rotate.
ALTER TABLE conversations ADD COLUMN keys_stale boolean NOT NULL DEFAULT false;
