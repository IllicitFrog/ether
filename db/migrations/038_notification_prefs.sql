-- Notification preferences: a space_notify row enables notifications for that
-- space (absence = muted, the default); chat is per user and defaults on.
ALTER TABLE users ADD COLUMN chat_notify boolean NOT NULL DEFAULT true;

CREATE TABLE space_notify (
    user_id uuid NOT NULL REFERENCES users (id) ON DELETE CASCADE,
    space_id uuid NOT NULL REFERENCES spaces (id) ON DELETE CASCADE,
    PRIMARY KEY (user_id, space_id)
);
