-- The board's uncategorized tab is a label, not a category row: threads filed
-- there carry no category at all. This stores the label the owner renames it
-- to (default 'General'), per board space.

CREATE TABLE IF NOT EXISTS board_prefs (
  space_id uuid PRIMARY KEY REFERENCES spaces(id) ON DELETE CASCADE,
  general_label text NOT NULL DEFAULT 'General'
);
