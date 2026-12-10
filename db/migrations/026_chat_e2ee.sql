-- End-to-end-encrypted chat. One ECDH identity per user: the server stores
-- the public key plus the private key sealed under that user's vault key
-- (zero-knowledge; empty for vault-less local-only identities). Conversation
-- keys are AES-GCM, wrapped per member via ECDH; message bodies are opaque
-- ciphertext from here on (iv='' marks pre-encryption plaintext rows).

CREATE TABLE IF NOT EXISTS chat_identities (
  user_id uuid PRIMARY KEY REFERENCES users(id) ON DELETE CASCADE,
  public_key text NOT NULL,        -- base64 SPKI of an ECDH P-256 public key
  blob text NOT NULL DEFAULT '',   -- private key sealed under the vault key
  iv text NOT NULL DEFAULT '',
  updated_at timestamptz NOT NULL DEFAULT now()
);

CREATE TABLE IF NOT EXISTS conversation_keys (
  conversation_id uuid NOT NULL REFERENCES conversations(id) ON DELETE CASCADE,
  user_id uuid NOT NULL REFERENCES users(id) ON DELETE CASCADE,
  wrapped_by uuid NOT NULL REFERENCES users(id) ON DELETE CASCADE,
  blob text NOT NULL,             -- conversation key wrapped for user_id
  iv text NOT NULL,
  created_at timestamptz NOT NULL DEFAULT now(),
  PRIMARY KEY (conversation_id, user_id)
);

ALTER TABLE messages ADD COLUMN IF NOT EXISTS iv text NOT NULL DEFAULT '';
