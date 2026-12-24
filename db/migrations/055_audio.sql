-- Audio: the music space kind. Files ride the ordinary node tree (so tray
-- folder-sync and backups work unchanged); this migration only adds the
-- metadata the player needs: per-track durations (measured by the first
-- browser that loads the file — the uploader when the web uploads it, the
-- first visitor for tray-synced files) and one shared transport per space
-- that editors drive and listeners follow.

CREATE TABLE audio_meta (
  node_id uuid PRIMARY KEY REFERENCES nodes (id) ON DELETE CASCADE,
  space_id uuid NOT NULL REFERENCES spaces (id) ON DELETE CASCADE,
  duration_ms bigint NOT NULL CHECK (duration_ms > 0 AND duration_ms < 43200000),
  measured_by uuid REFERENCES users (id) ON DELETE SET NULL,
  updated_at timestamptz NOT NULL DEFAULT now()
);
CREATE INDEX audio_meta_space_idx ON audio_meta (space_id);

-- The player: one row per audio space, created lazily on first control.
-- version is the optimistic-concurrency token for editor writes; updated_at
-- is the anchor every listener extrapolates position from, so a control
-- action is one write and no heartbeat traffic.
CREATE TABLE audio_player (
  space_id uuid PRIMARY KEY REFERENCES spaces (id) ON DELETE CASCADE,
  node_id uuid REFERENCES nodes (id) ON DELETE SET NULL,
  position_ms bigint NOT NULL DEFAULT 0 CHECK (position_ms >= 0 AND position_ms < 86400000),
  playing boolean NOT NULL DEFAULT FALSE,
  version bigint NOT NULL DEFAULT 0,
  updated_at timestamptz NOT NULL DEFAULT now(),
  updated_by uuid REFERENCES users (id) ON DELETE SET NULL
);
