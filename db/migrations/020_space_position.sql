-- Manual space ordering in settings: per-owner position. Backfill keeps the
-- current created_at order; new spaces append (create_space computes
-- MAX(position)+1).

ALTER TABLE spaces ADD COLUMN IF NOT EXISTS position bigint NOT NULL DEFAULT 0;

UPDATE spaces SET position = sub.rn
FROM (SELECT id, row_number() OVER (PARTITION BY owner_id ORDER BY created_at) - 1 AS rn
      FROM spaces) sub
WHERE spaces.id = sub.id;

CREATE INDEX IF NOT EXISTS spaces_owner_position_idx ON spaces (owner_id, position);
