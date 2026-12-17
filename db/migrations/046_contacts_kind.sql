-- Contacts: an address-book space kind. Each row is one person with the
-- standard card fields; linked_user_id optionally ties the entry to an
-- account — a local user (domain = '') or a friend-domain shadow (created
-- on demand by chat/resolve). Shadows vanish when a friendship is unwound,
-- so the link is SET NULL and the contact text survives on its own.
CREATE TABLE IF NOT EXISTS contacts (
    id uuid PRIMARY KEY DEFAULT gen_random_uuid(),
    space_id uuid NOT NULL REFERENCES spaces(id) ON DELETE CASCADE,
    name text NOT NULL,
    organization text NOT NULL DEFAULT '',
    emails text[] NOT NULL DEFAULT '{}',
    phones text[] NOT NULL DEFAULT '{}',
    address text NOT NULL DEFAULT '',
    birthday text NOT NULL DEFAULT '',
    notes text NOT NULL DEFAULT '',
    linked_user_id uuid REFERENCES users(id) ON DELETE SET NULL,
    author text NOT NULL DEFAULT '',
    created_at timestamptz NOT NULL DEFAULT now(),
    updated_at timestamptz NOT NULL DEFAULT now()
);

CREATE INDEX IF NOT EXISTS contacts_space_idx ON contacts (space_id, created_at DESC);
