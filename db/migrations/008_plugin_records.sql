ALTER TABLE spaces DROP CONSTRAINT IF EXISTS spaces_kind_check;

DROP TABLE IF EXISTS photo_meta;

CREATE TABLE plugin_records (
  id uuid PRIMARY KEY DEFAULT gen_random_uuid(),
  space_id uuid NOT NULL REFERENCES spaces (id) ON DELETE CASCADE,
  node_id uuid REFERENCES nodes (id) ON DELETE CASCADE,
  record_type text NOT NULL,
  sort_key text NOT NULL DEFAULT '',
  data jsonb NOT NULL DEFAULT '{}'::jsonb,
  created_by uuid REFERENCES users (id) ON DELETE SET NULL,
  created_at timestamptz NOT NULL DEFAULT now(),
  updated_at timestamptz NOT NULL DEFAULT now()
);

CREATE INDEX plugin_records_space_type_sort_idx
  ON plugin_records (space_id, record_type, sort_key DESC, created_at DESC);

CREATE UNIQUE INDEX plugin_records_space_node_type_idx
  ON plugin_records (space_id, node_id, record_type)
  WHERE node_id IS NOT NULL;
