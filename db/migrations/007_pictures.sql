ALTER TABLE spaces ADD COLUMN kind text NOT NULL DEFAULT 'files'
  CHECK (kind IN ('files', 'pictures'));

CREATE TABLE photo_meta (
  node_id uuid PRIMARY KEY REFERENCES nodes (id) ON DELETE CASCADE,
  version_id uuid,
  taken_at timestamptz,
  lat double precision,
  lon double precision,
  make text NOT NULL DEFAULT '',
  model text NOT NULL DEFAULT '',
  width integer NOT NULL DEFAULT 0,
  height integer NOT NULL DEFAULT 0,
  extracted_at timestamptz NOT NULL DEFAULT now()
);

CREATE INDEX photo_meta_taken_idx ON photo_meta (taken_at);

CREATE TABLE photo_thumbnails (
  version_id uuid NOT NULL,
  size integer NOT NULL,
  content bytea NOT NULL,
  created_at timestamptz NOT NULL DEFAULT now(),
  PRIMARY KEY (version_id, size)
);
