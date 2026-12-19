-- Shared users may edit any card in a notes space; recording the last editor
-- lets the view show foreign edits in that editor's hue (the author's hue
-- stays the card's identity).
ALTER TABLE notes ADD COLUMN edited_by text;
