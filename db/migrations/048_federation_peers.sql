-- Federation pairing moves from the [[friends]] config into the database:
-- an admin-to-admin request/approve handshake replaces hand-copied key
-- files.

CREATE TABLE federation_peers (
  id uuid PRIMARY KEY DEFAULT gen_random_uuid(),
  domain text UNIQUE NOT NULL,
  -- The peer's ed25519 instance public key, base64. The fingerprint the
  -- admin approved is derived from this and is the pairing trust anchor.
  public_key text NOT NULL,
  -- Who dials: "client" (this server dials the peer) or "server" (the peer
  -- dials us). Derived from the domain-name tie-break on both sides.
  pair text NOT NULL DEFAULT 'client',
  created_at timestamptz NOT NULL DEFAULT now(),
  updated_at timestamptz NOT NULL DEFAULT now()
);

CREATE TABLE federation_pair_requests (
  id uuid PRIMARY KEY DEFAULT gen_random_uuid(),
  domain text UNIQUE NOT NULL,
  -- Nullable: an outbound request doesn't know the peer key yet; the peer's
  -- pair/request POST pins it (and makes the row approvable).
  public_key text,
  fingerprint text,
  -- pending (waiting for an admin) | denied (kept for audit; a re-request
  -- flips it back to pending) | approved (paired)
  state text NOT NULL DEFAULT 'pending',
  requested_at timestamptz NOT NULL DEFAULT now()
);
