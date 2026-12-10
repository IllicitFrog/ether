-- Deleting a user used to trip NO ACTION FKs left over from their work in
-- other people's spaces (versions they committed there, shares and grants
-- they created), which made the retention purge — and admin user delete —
-- fail forever. References now survive with NULL attribution instead.
-- Also adds the missing versions(node_id) index used by history views and
-- the retention prune.

ALTER TABLE versions DROP CONSTRAINT versions_creator_id_fkey;
ALTER TABLE versions
  ADD CONSTRAINT versions_creator_id_fkey
  FOREIGN KEY (creator_id) REFERENCES users (id) ON DELETE SET NULL;

ALTER TABLE shares ALTER COLUMN created_by DROP NOT NULL;
ALTER TABLE shares DROP CONSTRAINT shares_created_by_fkey;
ALTER TABLE shares
  ADD CONSTRAINT shares_created_by_fkey
  FOREIGN KEY (created_by) REFERENCES users (id) ON DELETE SET NULL;

ALTER TABLE grants ALTER COLUMN granted_by DROP NOT NULL;
ALTER TABLE grants DROP CONSTRAINT grants_granted_by_fkey;
ALTER TABLE grants
  ADD CONSTRAINT grants_granted_by_fkey
  FOREIGN KEY (granted_by) REFERENCES users (id) ON DELETE SET NULL;

CREATE INDEX versions_node_idx ON versions (node_id, created_at DESC);
