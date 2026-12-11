-- Username identity: users are known by a unique username (name@host in
-- federation); email becomes an optional contact field. Author/actor label
-- columns follow the rename.

ALTER TABLE users ADD COLUMN IF NOT EXISTS username citext NOT NULL DEFAULT '';
ALTER TABLE users ADD COLUMN IF NOT EXISTS domain text NOT NULL DEFAULT '';

-- Backfill usernames from the email localpart, uniquifying case-insensitively
-- (cory@a.com and cory@b.com -> cory, cory2 by account age).
UPDATE users u SET username = base.username FROM (
  SELECT id,
         split_part(email, '@', 1)
           || CASE WHEN rn > 1 THEN rn::text ELSE '' END AS username
  FROM (
    SELECT id, email,
           row_number() OVER (PARTITION BY lower(split_part(email, '@', 1))
                              ORDER BY created_at) AS rn
    FROM users
  ) numbered
) base WHERE u.id = base.id AND u.username = '';

ALTER TABLE users ALTER COLUMN email DROP NOT NULL;
ALTER TABLE users DROP CONSTRAINT IF EXISTS users_email_key;
CREATE UNIQUE INDEX IF NOT EXISTS users_username_domain_idx ON users (username, domain);
-- Local emails stay unique among local accounts; remote principals keep
-- whatever their home server reports.
CREATE UNIQUE INDEX IF NOT EXISTS users_local_email_idx
  ON users (email) WHERE domain = '' AND email IS NOT NULL;

ALTER TABLE board_posts RENAME COLUMN author_email TO author;
ALTER TABLE calendar_events RENAME COLUMN author_email TO author;
ALTER TABLE calendar_polls RENAME COLUMN author_email TO author;
ALTER TABLE calendar_poll_votes RENAME COLUMN voter_email TO voter;
ALTER TABLE recipes RENAME COLUMN author_email TO author;
ALTER TABLE audit_log RENAME COLUMN actor_email TO actor;
ALTER TABLE login_throttles RENAME COLUMN email TO subject;
