-- Federation is gone: chat is local-only again. Drop the replication
-- plumbing (outbox, per-friend cursors), the mirror tags on conversations,
-- and every shadow principal (users rows that could only exist as remote
-- mirrors of another server's citizens — cascades clean their memberships,
-- key bags, grants and sessions). Databases that ran the later federation
-- branch lose its pairing, social and space-access tables, and the branch's
-- migration records go with them so the ledger reflects this tree only.
DROP TABLE IF EXISTS federation_outbox;
DROP TABLE IF EXISTS federation_state;
DROP TABLE IF EXISTS federation_space_access;
DROP TABLE IF EXISTS federation_pair_requests;
DROP TABLE IF EXISTS federation_peers;
DROP TABLE IF EXISTS friendships;
DROP TABLE IF EXISTS group_invites;

ALTER TABLE conversations
  DROP COLUMN IF EXISTS origin_domain,
  DROP COLUMN IF EXISTS origin_uuid;

DELETE FROM users WHERE domain <> '';

DELETE FROM schema_migrations WHERE name IN (
  '048_federation_peers',
  '049_federation_pair_requests_direction',
  '050_social',
  '051_group_invites',
  '052_federation_space_access');
