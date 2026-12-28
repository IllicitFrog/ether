-- Chat attachments: opaque client-encrypted blobs (AES-GCM under the
-- conversation's era key, same trust model as message bodies). One attachment
-- per message; unclaimed rows exist between upload and send, and die with
-- their conversation.
CREATE TABLE IF NOT EXISTS chat_attachments (
  id uuid PRIMARY KEY DEFAULT gen_random_uuid(),
  conversation_id uuid NOT NULL REFERENCES conversations(id) ON DELETE CASCADE,
  sender_id uuid NOT NULL REFERENCES users(id) ON DELETE CASCADE,
  name text NOT NULL DEFAULT '',
  mime text NOT NULL DEFAULT 'application/octet-stream',
  size integer NOT NULL DEFAULT 0, -- plaintext byte count (decoded length minus GCM tag)
  iv text NOT NULL,
  data text NOT NULL,
  created_at timestamptz NOT NULL DEFAULT now()
);

ALTER TABLE messages ADD COLUMN IF NOT EXISTS attachment_id
  uuid REFERENCES chat_attachments(id) ON DELETE SET NULL;
