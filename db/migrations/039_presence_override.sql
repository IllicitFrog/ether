-- Explicit presence reports from clients (app activity) win over the derived
-- session-activity ladder while they are fresh.
ALTER TABLE users ADD COLUMN presence_status text;
ALTER TABLE users ADD COLUMN presence_at timestamptz;
