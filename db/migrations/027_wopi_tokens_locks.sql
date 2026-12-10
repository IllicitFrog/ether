-- Office space kind: WOPI host support. Short-lived access tokens let the
-- external editor service (OnlyOffice/Collabora) read and write a document
-- on a member's behalf without ever holding an Ether session; the sha256
-- pattern mirrors sessions and share links. Locks carry WOPI LOCK state
-- across restarts.

CREATE TABLE IF NOT EXISTS wopi_tokens (
  token_hash text PRIMARY KEY,    -- sha256 hex of the raw access token
  user_id uuid NOT NULL REFERENCES users(id) ON DELETE CASCADE,
  node_id uuid NOT NULL REFERENCES nodes(id) ON DELETE CASCADE,
  can_write boolean NOT NULL,
  expires_at timestamptz NOT NULL,
  created_at timestamptz NOT NULL DEFAULT now()
);

CREATE INDEX IF NOT EXISTS wopi_tokens_node_idx ON wopi_tokens (node_id);

CREATE TABLE IF NOT EXISTS wopi_locks (
  node_id uuid PRIMARY KEY REFERENCES nodes(id) ON DELETE CASCADE,
  lock_value text NOT NULL,      -- opaque X-WOPI-Lock string from the editor
  user_id uuid NOT NULL REFERENCES users(id) ON DELETE CASCADE,
  expires_at timestamptz NOT NULL
);
