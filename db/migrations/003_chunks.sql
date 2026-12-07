CREATE TABLE chunks (
  hash bytea PRIMARY KEY CHECK (octet_length(hash) = 32),
  size bigint NOT NULL CHECK (size >= 0),
  stored_size bigint NOT NULL CHECK (stored_size >= 0),
  refcount integer NOT NULL DEFAULT 0 CHECK (refcount >= 0),
  encrypted boolean NOT NULL,
  compressed boolean NOT NULL,
  created_at timestamptz NOT NULL DEFAULT now()
);

CREATE INDEX chunks_refcount_idx ON chunks (refcount) WHERE refcount <= 0;

ALTER TABLE users ADD COLUMN quota_bytes bigint NOT NULL DEFAULT 0;
