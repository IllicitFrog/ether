-- Federation core, reinstated after the 048 removal: the signed peer
-- channel's durable plumbing (outbox + per-peer cursors), the admin-driven
-- pairing tables, and the conversation mirror tags. Pairing is admin-page
-- work — nothing here is fed from the config anymore.

-- Mirror tags on conversations: the creator's server is home, the peer
-- keeps a replica tagged with the home's identity.
ALTER TABLE conversations
  ADD COLUMN IF NOT EXISTS origin_domain text NOT NULL DEFAULT '',
  ADD COLUMN IF NOT EXISTS origin_uuid uuid;

-- Outbox: every event this server must tell a peer about, in durable
-- order. The peer pulls with a cursor and acks by advancing it; rows at or
-- below the acked cursor are pruned by the serving side.
CREATE TABLE IF NOT EXISTS federation_outbox (
  seq bigint GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
  domain text NOT NULL,           -- destination peer
  kind text NOT NULL,             -- conversation | membership | message |
                                  -- receipt | notification | notification-read |
                                  -- friend-request | friend-response |
                                  -- friend-remove | grant | grant-revoked |
                                  -- space-meta | space-deleted
  payload jsonb NOT NULL,
  created_at timestamptz NOT NULL DEFAULT now()
);
CREATE INDEX IF NOT EXISTS federation_outbox_domain_idx
  ON federation_outbox (domain, seq);

-- Per-peer replication progress: how far each direction has flowed.
CREATE TABLE IF NOT EXISTS federation_state (
  domain text PRIMARY KEY,
  pull_cursor bigint NOT NULL DEFAULT 0, -- peer's outbox seq last applied
  push_cursor bigint NOT NULL DEFAULT 0, -- my outbox seq last delivered
  last_contact timestamptz,
  updated_at timestamptz NOT NULL DEFAULT now()
);

-- Paired or TOFU-pinned peers. mode: 'paired' (an admin approved the
-- request/approve handshake — space sharing and full federation ride it)
-- or 'social' (auto-pinned by a first signed friend request over TLS; chat
-- and friendships work, cross-server space sharing does not).
CREATE TABLE IF NOT EXISTS federation_peers (
  id uuid PRIMARY KEY DEFAULT gen_random_uuid(),
  domain text UNIQUE NOT NULL,
  -- The peer's ed25519 instance public key, base64. The fingerprint the
  -- admin approved is derived from this and is the pairing trust anchor.
  public_key text NOT NULL,
  -- Who dials: "client" (this server dials the peer) or "server" (the peer
  -- dials us). Derived from the domain-name tie-break on both sides.
  pair text NOT NULL DEFAULT 'client',
  mode text NOT NULL DEFAULT 'social' CHECK (mode IN ('social', 'paired')),
  created_at timestamptz NOT NULL DEFAULT now(),
  updated_at timestamptz NOT NULL DEFAULT now()
);

-- Pairing handshake state. public_key is nullable: an outbound request
-- doesn't know the peer key yet; the peer's pair/request POST pins it.
CREATE TABLE IF NOT EXISTS federation_pair_requests (
  id uuid PRIMARY KEY DEFAULT gen_random_uuid(),
  domain text UNIQUE NOT NULL,
  public_key text,
  fingerprint text,
  -- pending (waiting for an admin) | denied (kept for audit; a re-request
  -- flips it back to pending) | approved (paired)
  state text NOT NULL DEFAULT 'pending',
  -- outbound = this server initiated (its pairing loop polls the row);
  -- inbound rows are the approver's mirror and are never polled.
  outbound boolean NOT NULL DEFAULT false,
  requested_at timestamptz NOT NULL DEFAULT now()
);
