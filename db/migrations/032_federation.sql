-- Federation v1: chat conversations mirrored across paired etherd servers.
-- The server where a conversation was created is its home; the friend keeps
-- a mirror replica tagged with the home's identity. Shadow principals are
-- users rows with a non-empty domain: they hold membership and wrapped keys
-- remotely and can never log in locally.

ALTER TABLE conversations
  ADD COLUMN IF NOT EXISTS origin_domain text NOT NULL DEFAULT '',
  ADD COLUMN IF NOT EXISTS origin_uuid uuid;

-- Outbox: every event this server must tell its friend about, in durable
-- order. The friend pulls with a cursor and acks by advancing it; rows at or
-- below the acked cursor are pruned by the serving side.
CREATE TABLE IF NOT EXISTS federation_outbox (
  seq bigint GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
  domain text NOT NULL,           -- destination friend
  kind text NOT NULL,             -- conversation | membership | message |
                                  -- receipt | notification | notification-read
  payload jsonb NOT NULL,
  created_at timestamptz NOT NULL DEFAULT now()
);
CREATE INDEX IF NOT EXISTS federation_outbox_domain_idx
  ON federation_outbox (domain, seq);

-- Mirror-side progress per friendship: how far each direction has flowed.
CREATE TABLE IF NOT EXISTS federation_state (
  domain text PRIMARY KEY,
  pull_cursor bigint NOT NULL DEFAULT 0, -- friend's outbox seq last applied
  push_cursor bigint NOT NULL DEFAULT 0, -- my outbox seq last delivered
  last_contact timestamptz,
  updated_at timestamptz NOT NULL DEFAULT now()
);
