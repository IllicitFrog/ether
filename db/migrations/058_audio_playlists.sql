-- Audio v3: user playlists and the queue-aware transport. Playing a playlist
-- makes it the shared queue for the room: audio_player carries the queue
-- context (playlist_id + the current item's position) and the advance loop
-- walks the items; without a queue it falls back to the name-ordered list.
-- repeat_mode rides the player row — the room repeats together. Deleting a
-- playlist detaches the transport (SET NULL) rather than stopping it.

CREATE TABLE audio_playlists (
  id uuid PRIMARY KEY DEFAULT gen_random_uuid(),
  space_id uuid NOT NULL REFERENCES spaces (id) ON DELETE CASCADE,
  name text NOT NULL,
  created_by uuid REFERENCES users (id) ON DELETE SET NULL,
  updated_by uuid REFERENCES users (id) ON DELETE SET NULL,
  created_at timestamptz NOT NULL DEFAULT now(),
  updated_at timestamptz NOT NULL DEFAULT now()
);
CREATE INDEX audio_playlists_space_idx ON audio_playlists (space_id);

-- Positions are renumbered from 0 on every rewrite; a hard-deleted track
-- cascades away and the advance query orders by position, so gaps are safe.
CREATE TABLE audio_playlist_items (
  playlist_id uuid NOT NULL REFERENCES audio_playlists (id) ON DELETE CASCADE,
  position integer NOT NULL CHECK (position >= 0),
  node_id uuid NOT NULL REFERENCES nodes (id) ON DELETE CASCADE,
  added_by uuid REFERENCES users (id) ON DELETE SET NULL,
  added_at timestamptz NOT NULL DEFAULT now(),
  PRIMARY KEY (playlist_id, position)
);

ALTER TABLE audio_player
  ADD COLUMN playlist_id uuid REFERENCES audio_playlists (id) ON DELETE SET NULL,
  ADD COLUMN playlist_pos integer CHECK (playlist_pos >= 0),
  ADD COLUMN repeat_mode text NOT NULL DEFAULT 'off'
    CHECK (repeat_mode IN ('off', 'all', 'one'));
