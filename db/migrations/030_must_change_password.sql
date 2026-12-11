-- Forced password rotation. Set for the boot-seeded default admin and by
-- admin-initiated resets; cleared by a successful self-service change.
ALTER TABLE users ADD COLUMN IF NOT EXISTS must_change_password boolean NOT NULL DEFAULT false;
