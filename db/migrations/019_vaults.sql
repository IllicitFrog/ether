-- Password manager vaults. Zero-knowledge: the server stores only client-
-- encrypted blobs (WebCrypto AES-GCM) plus KDF parameters; it never sees the
-- vault master password or any entry plaintext.

CREATE TABLE IF NOT EXISTS vaults (
  id uuid PRIMARY KEY DEFAULT gen_random_uuid(),
  user_id uuid NOT NULL REFERENCES users(id) ON DELETE CASCADE,
  name text NOT NULL,
  kdf text NOT NULL DEFAULT 'pbkdf2-sha256',
  salt text NOT NULL,             -- hex
  iterations int NOT NULL,
  check_blob text NOT NULL,       -- base64 iv:ciphertext of a known constant
  created_at timestamptz NOT NULL DEFAULT now(),
  updated_at timestamptz NOT NULL DEFAULT now()
);

CREATE UNIQUE INDEX IF NOT EXISTS vaults_user_idx ON vaults (user_id);

CREATE TABLE IF NOT EXISTS vault_items (
  id uuid PRIMARY KEY DEFAULT gen_random_uuid(),
  vault_id uuid NOT NULL REFERENCES vaults(id) ON DELETE CASCADE,
  blob text NOT NULL,             -- base64 AES-GCM ciphertext of the entry JSON
  iv text NOT NULL,               -- base64 nonce
  updated_at timestamptz NOT NULL DEFAULT now()
);

CREATE INDEX IF NOT EXISTS vault_items_vault_idx ON vault_items (vault_id, updated_at DESC);
