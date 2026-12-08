ALTER TABLE spaces ADD COLUMN IF NOT EXISTS deleted_at timestamptz;

CREATE INDEX IF NOT EXISTS spaces_deleted_idx ON spaces (deleted_at)
  WHERE deleted_at IS NOT NULL;

-- Instance-wide settings (admin-managed). Known keys:
--   space_grace_days: how long deleted spaces stay recoverable (default 30)
CREATE TABLE IF NOT EXISTS settings (
  key text PRIMARY KEY,
  value jsonb NOT NULL
);

INSERT INTO settings (key, value) VALUES ('space_grace_days', '30'::jsonb)
  ON CONFLICT (key) DO NOTHING;
