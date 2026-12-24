-- The social graph: friend requests between users on this domain and on
-- federated peer domains. Federated people are shadow principals (users with
-- domain <> ''), so one directed row per request serves both; 'accepted' is
-- the friendship. Rows survive federation revokes — the revoke keep-list
-- preserves every domain referenced here (see the prune rules in the repo).

CREATE TABLE friendships (
  id uuid PRIMARY KEY DEFAULT gen_random_uuid(),
  requester uuid NOT NULL REFERENCES users(id) ON DELETE CASCADE,
  addressee uuid NOT NULL REFERENCES users(id) ON DELETE CASCADE,
  -- pending (awaiting the addressee) | accepted | denied (kept so the
  -- requester's card can show it; a re-request flips it back to pending)
  state text NOT NULL DEFAULT 'pending'
    CHECK (state IN ('pending', 'accepted', 'denied')),
  created_at timestamptz NOT NULL DEFAULT now(),
  responded_at timestamptz,
  CHECK (requester <> addressee),
  UNIQUE (requester, addressee)
);

CREATE INDEX friendships_pending_addressee ON friendships (addressee) WHERE state = 'pending';
CREATE INDEX friendships_pending_requester ON friendships (requester) WHERE state = 'pending';
