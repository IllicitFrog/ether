-- Group invitations: adding someone to a sharing group now requires their
-- approval, mirroring friend requests. Invites live beside membership —
-- group access (grants) is computed from group_members only, so a pending
-- invite never leaks access. Local domain only: federated users cannot use
-- space grants across domains today, so there is nothing to approve into.

CREATE TABLE group_invites (
  id uuid PRIMARY KEY DEFAULT gen_random_uuid(),
  group_id uuid NOT NULL REFERENCES groups(id) ON DELETE CASCADE,
  invitee uuid NOT NULL REFERENCES users(id) ON DELETE CASCADE,
  invited_by uuid NOT NULL REFERENCES users(id) ON DELETE CASCADE,
  -- pending (awaiting the invitee) | accepted | denied (owner cancel or
  -- invitee decline, kept for audit; a re-invite flips it back to pending)
  state text NOT NULL DEFAULT 'pending'
    CHECK (state IN ('pending', 'accepted', 'denied')),
  created_at timestamptz NOT NULL DEFAULT now(),
  responded_at timestamptz,
  UNIQUE (group_id, invitee)
);

CREATE INDEX group_invites_pending_invitee ON group_invites (invitee) WHERE state = 'pending';
