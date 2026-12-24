-- Spaces shared across federation: one row per (local grantee, origin
-- domain, origin space). The origin server holds the space and its grants —
-- this table is the grantee's home-side registry that drives "Shared with
-- me" entries and the proxy routing. Populated by 'grant' / 'space-meta' /
-- 'space-deleted' outbox events from the origin; access itself is enforced
-- live by the origin on every proxied request.

CREATE TABLE federation_space_access (
  user_id uuid NOT NULL REFERENCES users(id) ON DELETE CASCADE,
  origin_domain text NOT NULL,
  origin_space_id uuid NOT NULL,
  space_name text NOT NULL DEFAULT '',
  space_kind text NOT NULL DEFAULT 'files',
  owner_username text NOT NULL DEFAULT '',
  role text NOT NULL DEFAULT 'viewer',
  granted_at timestamptz NOT NULL DEFAULT now(),
  PRIMARY KEY (user_id, origin_domain, origin_space_id)
);

CREATE INDEX federation_space_access_user_idx ON federation_space_access (user_id);
