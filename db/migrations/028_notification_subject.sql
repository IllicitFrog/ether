-- Notifications gain the subject they point at (conversation id, space id),
-- so viewing that subject can consume them.
ALTER TABLE notifications ADD COLUMN subject_id text NOT NULL DEFAULT '';

CREATE INDEX notifications_subject_idx ON notifications (user_id, kind, subject_id);
