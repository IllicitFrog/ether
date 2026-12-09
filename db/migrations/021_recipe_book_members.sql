-- Recipes can live in several books at once: a membership table replaces the
-- single book_id column. Deleting a book just removes its memberships.

CREATE TABLE IF NOT EXISTS recipe_book_members (
  recipe_id uuid NOT NULL REFERENCES recipes(id) ON DELETE CASCADE,
  book_id uuid NOT NULL REFERENCES recipe_books(id) ON DELETE CASCADE,
  created_at timestamptz NOT NULL DEFAULT now(),
  PRIMARY KEY (recipe_id, book_id)
);

INSERT INTO recipe_book_members (recipe_id, book_id)
SELECT id, book_id FROM recipes WHERE book_id IS NOT NULL
ON CONFLICT DO NOTHING;

ALTER TABLE recipes DROP COLUMN IF EXISTS book_id;

CREATE INDEX IF NOT EXISTS recipe_book_members_book_idx ON recipe_book_members (book_id);
