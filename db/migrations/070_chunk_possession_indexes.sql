-- The possession gate (067) runs two predicates that had no index: the 7-day
-- prune of chunk_uploads fires after every ingest, and the read-grant clause
-- looks chunk_refs up by chunk hash for every committed hash that is not
-- freshly staged. Both were table scans per request.
CREATE INDEX IF NOT EXISTS chunk_uploads_user_created_idx ON chunk_uploads (user_id, created_at);
CREATE INDEX IF NOT EXISTS chunk_refs_chunk_idx ON chunk_refs (chunk_id);
