-- Note bodies become lines with per-line authorship: a shared shopping list,
-- not a text blob. body stores a JSON array of {"t": text, "a": author}.
-- Existing plain-text bodies convert with every line credited to the note's
-- author.
ALTER TABLE notes DROP CONSTRAINT notes_body_check;

DO $$
DECLARE
  r record;
BEGIN
  FOR r IN SELECT id, body, author FROM notes LOOP
    UPDATE notes SET body = (
      SELECT COALESCE(jsonb_agg(jsonb_build_object('t', line, 'a', author) ORDER BY ord),
                      '[]'::jsonb)
      FROM unnest(string_to_array(r.body, chr(10))) WITH ORDINALITY AS s(line, ord)
    )::text WHERE id = r.id;
  END LOOP;
END $$;

ALTER TABLE notes ALTER COLUMN body DROP DEFAULT;
ALTER TABLE notes ALTER COLUMN body TYPE jsonb USING body::jsonb;
ALTER TABLE notes ALTER COLUMN body SET DEFAULT '[]'::jsonb;
