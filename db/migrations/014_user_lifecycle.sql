-- Admin user deletion (soft-delete with configurable grace period, default 30d)
-- and registration approval mode ('public' vs 'approval').

ALTER TABLE users ADD COLUMN IF NOT EXISTS approved boolean NOT NULL DEFAULT true;
ALTER TABLE users ADD COLUMN IF NOT EXISTS deleted_at timestamptz;

CREATE INDEX IF NOT EXISTS users_deleted_idx ON users (deleted_at)
  WHERE deleted_at IS NOT NULL;

INSERT INTO settings (key, value) VALUES ('user_grace_days', '30'::jsonb)
  ON CONFLICT (key) DO NOTHING;
INSERT INTO settings (key, value) VALUES ('registration_mode', '"public"'::jsonb)
  ON CONFLICT (key) DO NOTHING;
