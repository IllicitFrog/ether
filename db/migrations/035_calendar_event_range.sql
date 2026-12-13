-- Events may span a range (multi-day, or a same-day time window); an end
-- before the start is nonsense the database itself should refuse.
ALTER TABLE calendar_events
  ADD CONSTRAINT calendar_events_range CHECK (ends_at IS NULL OR ends_at >= starts_at);
