-- Resized previews for recipe pictures. The card grid and picture manager
-- used to pull multi-megabyte originals per tile; these cached JPEG re-encodes
-- (generated on first request, like photo_thumbnails) keep recipe-heavy
-- spaces light. Recipe images have no versions, so they cache beside the
-- image row rather than in photo_thumbnails.
CREATE TABLE IF NOT EXISTS recipe_thumbnails (
  image_id uuid NOT NULL REFERENCES recipe_images (id) ON DELETE CASCADE,
  size int NOT NULL,
  content bytea NOT NULL,
  PRIMARY KEY (image_id, size)
);
