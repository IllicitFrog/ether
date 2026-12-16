-- Chat key eras. A conversation key set is rewritten as a numbered era:
-- conversation create seeds era 0, adding a member appends a new era (old
-- eras stay — existing members keep their history, the newcomer only gets
-- the new one), and replacing a member's chat key mints a fresh era that
-- deletes the old wraps (the hard cut: pre-change messages lock for
-- everyone). Messages carry the era they were sealed under, so a reader
-- decrypts exactly the eras they hold wraps for.

ALTER TABLE conversation_keys
  ADD COLUMN IF NOT EXISTS generation int NOT NULL DEFAULT 0;

ALTER TABLE conversation_keys DROP CONSTRAINT IF EXISTS conversation_keys_pkey;
ALTER TABLE conversation_keys
  ADD PRIMARY KEY (conversation_id, user_id, generation);

ALTER TABLE messages
  ADD COLUMN IF NOT EXISTS key_generation int NOT NULL DEFAULT 0;
