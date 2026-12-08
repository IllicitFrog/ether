-- Recipe book spaces: recipes with tags, servings/times, source links and
-- scraped metadata, organized into books (collections).

CREATE TABLE IF NOT EXISTS recipe_books (
  id uuid PRIMARY KEY DEFAULT gen_random_uuid(),
  space_id uuid NOT NULL REFERENCES spaces(id) ON DELETE CASCADE,
  name text NOT NULL,
  created_at timestamptz NOT NULL DEFAULT now()
);

CREATE TABLE IF NOT EXISTS recipes (
  id uuid PRIMARY KEY DEFAULT gen_random_uuid(),
  space_id uuid NOT NULL REFERENCES spaces(id) ON DELETE CASCADE,
  book_id uuid REFERENCES recipe_books(id) ON DELETE SET NULL,
  title text NOT NULL,
  description text NOT NULL DEFAULT '',
  ingredients jsonb NOT NULL DEFAULT '[]',
  steps jsonb NOT NULL DEFAULT '[]',
  tags text[] NOT NULL DEFAULT '{}',
  servings text NOT NULL DEFAULT '',
  prep_minutes int,
  cook_minutes int,
  source_url text NOT NULL DEFAULT '',
  image_url text NOT NULL DEFAULT '',
  author_email text NOT NULL,
  created_at timestamptz NOT NULL DEFAULT now()
);

CREATE INDEX IF NOT EXISTS recipes_space_idx ON recipes (space_id, created_at DESC);
CREATE INDEX IF NOT EXISTS recipe_books_space_idx ON recipe_books (space_id, name);
