-- Key bags carry their wrapper's public key. Unwrapping an era must not
-- depend on the wrapper still being around: their membership ends when they
-- leave and their identity row dies with their account, but the wraps they
-- made for others stay behind and keep the history readable.

ALTER TABLE conversation_keys
  ADD COLUMN IF NOT EXISTS wrapped_by_key text NOT NULL DEFAULT '';

-- Backfill from the identity table before accounts prune it.
UPDATE conversation_keys k
  SET wrapped_by_key = i.public_key
  FROM chat_identities i
  WHERE i.user_id = k.wrapped_by AND k.wrapped_by_key = '';

-- A deleted account must not cascade its wraps for others away.
ALTER TABLE conversation_keys ALTER COLUMN wrapped_by DROP NOT NULL;
ALTER TABLE conversation_keys DROP CONSTRAINT IF EXISTS conversation_keys_wrapped_by_fkey;
ALTER TABLE conversation_keys
  ADD CONSTRAINT conversation_keys_wrapped_by_fkey
  FOREIGN KEY (wrapped_by) REFERENCES users(id) ON DELETE SET NULL;
