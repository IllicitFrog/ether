-- Presence: the freshest live session activity distinguishes online from away.
ALTER TABLE sessions ADD COLUMN last_used_at timestamptz;
