-- Notes space kind: flat note cards (title + body), Keep-style. Pinned cards
-- float to the top. Bodies are plain text rendered with newlines preserved;
-- the space's discussion area rides the board_posts table (its routes are
-- per-space, not per-kind), so nothing is stored here for it.
CREATE TABLE notes (
  id uuid PRIMARY KEY DEFAULT gen_random_uuid(),
  space_id uuid NOT NULL REFERENCES spaces (id) ON DELETE CASCADE,
  author text NOT NULL,
  title text NOT NULL CHECK (title <> '' AND length(title) <= 200),
  body text NOT NULL DEFAULT '' CHECK (length(body) <= 20000),
  pinned_at timestamptz,
  created_at timestamptz NOT NULL DEFAULT now(),
  updated_at timestamptz NOT NULL DEFAULT now()
);
CREATE INDEX notes_space_idx ON notes (space_id);
