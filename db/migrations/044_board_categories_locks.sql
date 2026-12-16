-- Board categories (two levels) and thread locks. Categories live per space;
-- a sub-category carries its parent and may itself never be a parent, so the
-- tree never grows past category → sub. Threads file into either level or
-- stay uncategorized (the UI's "General"); deleting a category leaves its
-- threads there via ON DELETE SET NULL. A thread lock freezes discussion:
-- locked_at stamps the moment and the repo layer refuses new replies, while
-- authors keep editing their own posts.

CREATE TABLE IF NOT EXISTS board_categories (
  id uuid PRIMARY KEY DEFAULT gen_random_uuid(),
  space_id uuid NOT NULL REFERENCES spaces(id) ON DELETE CASCADE,
  parent_id uuid REFERENCES board_categories(id) ON DELETE CASCADE,
  name text NOT NULL,
  position int NOT NULL DEFAULT 0,
  created_at timestamptz NOT NULL DEFAULT now()
);

CREATE INDEX IF NOT EXISTS board_categories_space_idx
  ON board_categories (space_id, position);

ALTER TABLE board_posts
  ADD COLUMN IF NOT EXISTS category_id uuid REFERENCES board_categories(id) ON DELETE SET NULL,
  ADD COLUMN IF NOT EXISTS locked_at timestamptz;
