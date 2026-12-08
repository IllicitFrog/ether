-- Optional title/cover image for board threads, referencing an uploaded node
-- in the board space so the thread list can render a crisp square thumbnail.

ALTER TABLE board_posts
  ADD COLUMN IF NOT EXISTS cover_node_id uuid REFERENCES nodes(id) ON DELETE SET NULL;
