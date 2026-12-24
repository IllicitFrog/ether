-- Audio tracks whose duration nobody knows yet (TagLib could not parse the
-- file and no browser has measured it). 0 means unknown; the advance pass
-- skips such rows instead of ending the track right after its start, and
-- the web client fills the real value in the first time it plays the file.

ALTER TABLE audio_meta DROP CONSTRAINT audio_meta_duration_ms_check;
ALTER TABLE audio_meta ADD CONSTRAINT audio_meta_duration_ms_check
  CHECK (duration_ms >= 0 AND duration_ms < 43200000);
