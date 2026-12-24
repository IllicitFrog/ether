-- Audio v2: commit-time tag extraction (TagLib, via etheraudio) fills the
-- side table with title/artist/album/track/year/genre, server-measured
-- durations (the browser probe stays a fallback for unparseable formats),
-- and the embedded front cover. Covers are deduped per space — an album's
-- tracks share one image — and are derived data charged to no quota.
-- Deleting a referenced cover would leave dangling pointers, so covers are
-- removed only by the orphan sweep after audio_meta rows cascade away.

CREATE TABLE audio_covers (
  space_id uuid NOT NULL REFERENCES spaces (id) ON DELETE CASCADE,
  hash bytea NOT NULL,
  data bytea NOT NULL,
  mime text NOT NULL,
  PRIMARY KEY (space_id, hash)
);

ALTER TABLE audio_meta
  ADD COLUMN title text,
  ADD COLUMN artist text,
  ADD COLUMN album text,
  ADD COLUMN album_artist text,
  ADD COLUMN track_no integer CHECK (track_no >= 0),
  ADD COLUMN disc_no integer CHECK (disc_no >= 0),
  ADD COLUMN year integer CHECK (year >= 0 AND year <= 2200),
  ADD COLUMN genre text,
  ADD COLUMN codec text,
  ADD COLUMN bitrate_kbps integer CHECK (bitrate_kbps > 0),
  ADD COLUMN sample_rate_hz integer CHECK (sample_rate_hz > 0),
  ADD COLUMN channels smallint CHECK (channels > 0),
  ADD COLUMN cover_hash bytea,
  ADD COLUMN cover_mime text,
  ADD CONSTRAINT audio_meta_cover_fk
    FOREIGN KEY (space_id, cover_hash) REFERENCES audio_covers (space_id, hash);
