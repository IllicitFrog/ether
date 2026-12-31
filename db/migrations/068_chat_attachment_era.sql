-- Attachments record the key era their bytes were sealed under: a chat-key
-- replace cuts every prior era, so a send claiming a foreign-era attachment
-- would be unreadable forever and must be refused up front. NULL stays
-- accepted (rows uploaded before eras were recorded).
ALTER TABLE chat_attachments ADD COLUMN key_generation integer;
