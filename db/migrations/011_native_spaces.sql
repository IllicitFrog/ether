-- Native spaces: the message board and photo metadata move out of the removed
-- scrii plugin_records store into first-class tables. Existing records are
-- carried over (board post ids are preserved so replies keep their threads),
-- then the plugin tables are dropped.

CREATE TABLE IF NOT EXISTS board_posts (
    id uuid PRIMARY KEY DEFAULT gen_random_uuid(),
    space_id uuid NOT NULL REFERENCES spaces(id) ON DELETE CASCADE,
    parent_id uuid REFERENCES board_posts(id) ON DELETE CASCADE,
    author_email text NOT NULL,
    title text NOT NULL DEFAULT '',
    body_md text NOT NULL,
    created_at timestamptz NOT NULL DEFAULT now()
);

CREATE INDEX IF NOT EXISTS board_posts_space_created_idx ON board_posts (space_id, created_at);

CREATE TABLE IF NOT EXISTS photo_meta (
    node_id uuid PRIMARY KEY REFERENCES nodes(id) ON DELETE CASCADE,
    space_id uuid NOT NULL REFERENCES spaces(id) ON DELETE CASCADE,
    taken_at text NOT NULL DEFAULT '',
    lat double precision,
    lon double precision,
    make text NOT NULL DEFAULT '',
    model text NOT NULL DEFAULT '',
    width integer NOT NULL DEFAULT 0,
    height integer NOT NULL DEFAULT 0,
    updated_at timestamptz NOT NULL DEFAULT now()
);

CREATE INDEX IF NOT EXISTS photo_meta_space_idx ON photo_meta (space_id);

INSERT INTO board_posts (id, space_id, author_email, title, body_md, created_at)
SELECT r.id, r.space_id, coalesce(r.data->>'author', ''),
       coalesce(r.data->>'title', ''), coalesce(r.data->>'body', ''), r.created_at
FROM plugin_records r
WHERE r.record_type = 'thread'
ON CONFLICT (id) DO NOTHING;

INSERT INTO board_posts (id, space_id, parent_id, author_email, body_md, created_at)
SELECT r.id, r.space_id, (r.data->>'thread_id')::uuid, coalesce(r.data->>'author', ''),
       coalesce(r.data->>'body', ''), r.created_at
FROM plugin_records r
WHERE r.record_type = 'reply' AND r.data ? 'thread_id'
  AND EXISTS (SELECT 1 FROM plugin_records t
              WHERE t.id = (r.data->>'thread_id')::uuid
                AND t.space_id = r.space_id
                AND t.record_type = 'thread')
ON CONFLICT (id) DO NOTHING;

INSERT INTO photo_meta (node_id, space_id, taken_at, lat, lon, make, model, width, height)
SELECT r.node_id::uuid, r.space_id,
       coalesce(r.data->>'taken_at', ''),
       (r.data->>'lat')::double precision,
       (r.data->>'lon')::double precision,
       coalesce(r.data->>'make', ''), coalesce(r.data->>'model', ''),
       coalesce((r.data->>'width')::int, 0), coalesce((r.data->>'height')::int, 0)
FROM plugin_records r
WHERE r.record_type = 'photo' AND r.node_id IS NOT NULL
  AND EXISTS (SELECT 1 FROM nodes n WHERE n.id = r.node_id)
ON CONFLICT (node_id) DO NOTHING;

DROP TABLE IF EXISTS plugin_records;
DROP TABLE IF EXISTS plugin_state;
