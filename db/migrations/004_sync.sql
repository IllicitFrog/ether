CREATE TABLE spaces (
  id uuid PRIMARY KEY DEFAULT gen_random_uuid(),
  owner_id uuid NOT NULL REFERENCES users (id) ON DELETE CASCADE,
  name text NOT NULL CHECK (name <> ''),
  retention_versions integer NOT NULL DEFAULT 10 CHECK (retention_versions >= 0),
  created_at timestamptz NOT NULL DEFAULT now()
);

CREATE TABLE nodes (
  id uuid PRIMARY KEY DEFAULT gen_random_uuid(),
  space_id uuid NOT NULL REFERENCES spaces (id) ON DELETE CASCADE,
  parent_id uuid REFERENCES nodes (id) ON DELETE CASCADE,
  name text NOT NULL CHECK (name <> ''),
  is_dir boolean NOT NULL,
  current_version_id uuid,
  deleted_at timestamptz,
  created_at timestamptz NOT NULL DEFAULT now()
);

CREATE INDEX nodes_parent_idx ON nodes (space_id, parent_id);
CREATE UNIQUE INDEX nodes_live_name_idx
  ON nodes (space_id, COALESCE(parent_id, '00000000-0000-0000-0000-000000000000'::uuid), name)
  WHERE deleted_at IS NULL;

CREATE TABLE versions (
  id uuid PRIMARY KEY DEFAULT gen_random_uuid(),
  node_id uuid NOT NULL REFERENCES nodes (id) ON DELETE CASCADE,
  size bigint NOT NULL CHECK (size >= 0),
  creator_id uuid REFERENCES users (id),
  created_at timestamptz NOT NULL DEFAULT now()
);

ALTER TABLE nodes
  ADD CONSTRAINT nodes_current_version_fk FOREIGN KEY (current_version_id) REFERENCES versions (id);

CREATE TABLE chunk_refs (
  version_id uuid NOT NULL REFERENCES versions (id) ON DELETE CASCADE,
  chunk_id bytea NOT NULL REFERENCES chunks (hash) ON DELETE RESTRICT,
  idx integer NOT NULL CHECK (idx >= 0),
  plain_offset bigint NOT NULL CHECK (plain_offset >= 0),
  size bigint NOT NULL CHECK (size >= 0),
  PRIMARY KEY (version_id, idx)
);

CREATE TABLE journal (
  space_id uuid NOT NULL REFERENCES spaces (id) ON DELETE CASCADE,
  seq bigint NOT NULL CHECK (seq > 0),
  node_id uuid NOT NULL,
  kind text NOT NULL,
  name text NOT NULL,
  parent_id uuid,
  version_id uuid,
  is_dir boolean NOT NULL DEFAULT false,
  size bigint NOT NULL DEFAULT 0,
  actor_id uuid,
  ts timestamptz NOT NULL DEFAULT now(),
  PRIMARY KEY (space_id, seq)
);

ALTER TABLE users ADD COLUMN used_bytes bigint NOT NULL DEFAULT 0;
