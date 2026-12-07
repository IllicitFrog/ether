CREATE TABLE shares (
  id uuid PRIMARY KEY DEFAULT gen_random_uuid(),
  node_id uuid NOT NULL REFERENCES nodes (id) ON DELETE CASCADE,
  created_by uuid NOT NULL REFERENCES users (id),
  perms text NOT NULL DEFAULT 'read' CHECK (perms IN ('read', 'rw')),
  link_token_hash text UNIQUE,
  password_hash text,
  expires_at timestamptz,
  created_at timestamptz NOT NULL DEFAULT now()
);

CREATE INDEX shares_node_idx ON shares (node_id);

CREATE EXTENSION IF NOT EXISTS pg_trgm;
CREATE INDEX nodes_name_trgm ON nodes USING gin (name gin_trgm_ops);
