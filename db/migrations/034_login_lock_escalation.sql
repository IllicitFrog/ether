-- Login lockout escalation: each lockout episode lasts longer than the last
-- (1m -> 5m -> 30m -> 2h, capped), so repeated attacks stay annoying without
-- becoming a permanent account kill switch. lock_level counts episodes;
-- a successful login resets both the counter and the level.
ALTER TABLE login_throttles
  ADD COLUMN IF NOT EXISTS lock_level int NOT NULL DEFAULT 0;
