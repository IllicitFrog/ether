-- Chunk possession: which user has staged which chunk. Commit and restore
-- gate client-supplied manifest hashes on this (plus the read grants), so a
-- merely learned hash can no longer reference — and then read — another
-- tenant's bytes.
CREATE TABLE IF NOT EXISTS chunk_uploads (
  user_id uuid NOT NULL REFERENCES users(id) ON DELETE CASCADE,
  hash bytea NOT NULL,
  created_at timestamptz NOT NULL DEFAULT now(),
  PRIMARY KEY (user_id, hash)
);
