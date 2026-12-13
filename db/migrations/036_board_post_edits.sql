-- Edited messages keep their creation time and gain an edit stamp.
ALTER TABLE board_posts ADD COLUMN edited_at timestamptz;
