-- One-time vault recovery code support. The client derives a wrap key from a
-- randomly generated code (PBKDF2, its own salt) and stores the raw vault key
-- sealed under it; the server only ever sees salt + ciphertext, so knowing the
-- code is the only way in besides the master password.

ALTER TABLE vaults ADD COLUMN IF NOT EXISTS recovery_salt text NOT NULL DEFAULT '';
ALTER TABLE vaults ADD COLUMN IF NOT EXISTS recovery_blob text NOT NULL DEFAULT '';
