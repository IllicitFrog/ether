-- Call availability: stamped while a call-capable client (tray, phone) has
-- its events socket live, cleared when the last one leaves. Web sessions
-- never stamp it — web clients do not join calls.
ALTER TABLE users ADD COLUMN call_ready_at timestamptz;
