-- Login lockout: 3 consecutive failed logins lock the email for 3 minutes.
-- DB-backed (unlike the in-memory per-minute limiter) so restarts do not
-- reset an attacker's progress; a successful login clears the counter.

CREATE TABLE IF NOT EXISTS login_throttles (
  email text PRIMARY KEY,
  failed int NOT NULL DEFAULT 0,
  locked_until timestamptz NOT NULL DEFAULT 'epoch',
  updated_at timestamptz NOT NULL DEFAULT now()
);
