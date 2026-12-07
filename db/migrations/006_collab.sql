CREATE TABLE groups (
  id uuid PRIMARY KEY DEFAULT gen_random_uuid(),
  name text NOT NULL CHECK (name <> ''),
  owner_id uuid NOT NULL REFERENCES users (id) ON DELETE CASCADE,
  created_at timestamptz NOT NULL DEFAULT now()
);

CREATE TABLE group_members (
  group_id uuid NOT NULL REFERENCES groups (id) ON DELETE CASCADE,
  user_id uuid NOT NULL REFERENCES users (id) ON DELETE CASCADE,
  added_at timestamptz NOT NULL DEFAULT now(),
  PRIMARY KEY (group_id, user_id)
);

CREATE INDEX group_members_user_idx ON group_members (user_id);

-- Access grants. node_id NULL = the whole space; otherwise the node and,
-- by inheritance, everything below it. Space owners bypass grants entirely.
CREATE TABLE grants (
  id uuid PRIMARY KEY DEFAULT gen_random_uuid(),
  space_id uuid NOT NULL REFERENCES spaces (id) ON DELETE CASCADE,
  node_id uuid REFERENCES nodes (id) ON DELETE CASCADE,
  principal_type text NOT NULL CHECK (principal_type IN ('user', 'group')),
  principal_id uuid NOT NULL,
  role text NOT NULL CHECK (role IN ('viewer', 'editor')),
  granted_by uuid NOT NULL REFERENCES users (id),
  created_at timestamptz NOT NULL DEFAULT now()
);

CREATE UNIQUE INDEX grants_node_uniq ON grants (node_id, principal_type, principal_id)
  WHERE node_id IS NOT NULL;

CREATE UNIQUE INDEX grants_space_uniq ON grants (space_id, principal_type, principal_id)
  WHERE node_id IS NULL;

CREATE INDEX grants_node_idx ON grants (node_id) WHERE node_id IS NOT NULL;

CREATE INDEX grants_space_idx ON grants (space_id) WHERE node_id IS NULL;

CREATE INDEX grants_principal_idx ON grants (principal_type, principal_id);
