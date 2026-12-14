-- Chat and notification inserts ping the journal channel: the ws hub fans
-- 'user:<id>' pings to each recipient's open events socket, so clients
-- refresh on arrival instead of polling. Triggers rather than route hooks —
-- federation ingest and local sends write the same rows.
CREATE FUNCTION chat_message_push() RETURNS trigger AS $$
BEGIN
  PERFORM pg_notify('ether_journal', 'user:' || m.user_id || ':chat')
    FROM conversation_members m
   WHERE m.conversation_id = NEW.conversation_id
     AND m.user_id <> NEW.sender_id;
  RETURN NEW;
END; $$ LANGUAGE plpgsql;

CREATE TRIGGER messages_push AFTER INSERT ON messages
FOR EACH ROW EXECUTE FUNCTION chat_message_push();

CREATE FUNCTION notification_push() RETURNS trigger AS $$
BEGIN
  PERFORM pg_notify('ether_journal', 'user:' || NEW.user_id || ':notif');
  RETURN NEW;
END; $$ LANGUAGE plpgsql;

CREATE TRIGGER notifications_push AFTER INSERT ON notifications
FOR EACH ROW EXECUTE FUNCTION notification_push();
