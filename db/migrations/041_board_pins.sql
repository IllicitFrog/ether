-- Pinned threads float to the top of the board; the owner's privilege, and
-- only threads (never replies) can carry a pin.
ALTER TABLE board_posts ADD COLUMN pinned_at timestamptz;
