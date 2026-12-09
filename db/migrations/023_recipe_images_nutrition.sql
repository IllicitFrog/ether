-- Recipes carry a slideshow of pictures (first one is the thumbnail) and
-- scraped nutrition facts. Replaces the single image_url column.

ALTER TABLE recipes ADD COLUMN IF NOT EXISTS image_urls text[] NOT NULL DEFAULT '{}';
UPDATE recipes SET image_urls = ARRAY[image_url] WHERE image_url IS NOT NULL AND image_url <> '';
ALTER TABLE recipes ADD COLUMN IF NOT EXISTS nutrition jsonb NOT NULL DEFAULT '{}';
ALTER TABLE recipes DROP COLUMN IF EXISTS image_url;
