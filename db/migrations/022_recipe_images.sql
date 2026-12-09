-- Uploaded recipe pictures. Bytes live in the chunk store (compressed,
-- encrypted at rest, refcounted); this table maps a stable id to its chunk
-- and mime so recipes can reference /api/v1/spaces/{sid}/recipe-images/{id}.

CREATE TABLE IF NOT EXISTS recipe_images (
  id uuid PRIMARY KEY DEFAULT gen_random_uuid(),
  space_id uuid NOT NULL REFERENCES spaces(id) ON DELETE CASCADE,
  mime text NOT NULL,
  size bigint NOT NULL,
  chunk_hash bytea NOT NULL,
  uploaded_by text NOT NULL,
  created_at timestamptz NOT NULL DEFAULT now()
);

CREATE INDEX IF NOT EXISTS recipe_images_space_idx ON recipe_images (space_id);
