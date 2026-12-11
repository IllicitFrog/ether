-- Ownership transfer, stage 1: pending offers for spaces. Storage billing
-- follows spaces.owner_id, so handing a space to someone means moving its
-- byte accounting onto their quota — the recipient must accept before the
-- swap happens. One pending offer per space; groups transfer directly
-- (owner_id on groups, no accounting attached).

CREATE TABLE IF NOT EXISTS space_transfer_offers (
  space_id uuid PRIMARY KEY REFERENCES spaces (id) ON DELETE CASCADE,
  from_id uuid NOT NULL REFERENCES users (id) ON DELETE CASCADE,
  to_id uuid NOT NULL REFERENCES users (id) ON DELETE CASCADE,
  created_at timestamptz NOT NULL DEFAULT now()
);
