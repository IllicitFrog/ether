-- Fediverse citizen: one ActivityPub actor per user (admin-approved), like the
-- vault is one per user. The actor speaks for its user under fediverse.domain;
-- its private key is server-held signing material (the server is the speaker),
-- never a vault/E2EE key. Cached remote content is per actor, NOT per space:
-- the fediverse view is personal, vault-style (nothing to share).
--
-- Deliveries are the outbound queue: a compose fans out one row per follower
-- inbox, retried with backoff by the fediverse loop until done or dead.
-- Items are the inbound timeline cache, deduped per actor by the remote
-- activity/object URI (senders retry; processing must be idempotent).
-- Media rows account for cached remote bytes in the chunk store — gc counts
-- them beside chunk_refs and recipe_images.

CREATE TABLE fediverse_actors (
  id uuid PRIMARY KEY DEFAULT gen_random_uuid(),
  user_id uuid NOT NULL UNIQUE REFERENCES users (id) ON DELETE CASCADE,
  handle text NOT NULL UNIQUE CHECK (handle <> '' AND length(handle) <= 100),
  -- RSA-2048 PEM pair generated server-side at approval; the public half is
  -- served in the actor document (keyId = actor url#main-key).
  public_key_pem text NOT NULL CHECK (length(public_key_pem) <= 1000),
  private_key_pem text NOT NULL CHECK (length(private_key_pem) <= 3000),
  state text NOT NULL DEFAULT 'pending'
    CHECK (state IN ('pending', 'approved', 'rejected')),
  requested_at timestamptz NOT NULL DEFAULT now(),
  decided_at timestamptz,
  -- Admin note on a rejection ("handle impersonates", etc).
  note text NOT NULL DEFAULT '' CHECK (length(note) <= 500)
);

CREATE INDEX fediverse_actors_state_idx ON fediverse_actors (state, requested_at);

CREATE TABLE fediverse_follows (
  id uuid PRIMARY KEY DEFAULT gen_random_uuid(),
  actor_id uuid NOT NULL REFERENCES fediverse_actors (id) ON DELETE CASCADE,
  -- The remote actor's canonical id URI; unique PER FOLLOWING ACTOR (two
  -- users may follow the same peer independently).
  remote_actor text NOT NULL CHECK (length(remote_actor) <= 2000),
  UNIQUE (actor_id, remote_actor),
  remote_handle text NOT NULL DEFAULT '' CHECK (length(remote_handle) <= 200),
  -- best inbox for delivery: sharedInbox when the remote advertises one.
  inbox text NOT NULL CHECK (length(inbox) <= 2000),
  -- pending = Follow sent, no Accept yet; failed = delivery gave up.
  state text NOT NULL DEFAULT 'pending'
    CHECK (state IN ('pending', 'accepted', 'failed')),
  -- The follower's verbatim Follow activity: the Accept we send back
  -- embeds it (the sender dedupes on its own activity id).
  follow_activity jsonb NOT NULL DEFAULT '{}'::jsonb,
  last_error text NOT NULL DEFAULT '' CHECK (length(last_error) <= 500),
  created_at timestamptz NOT NULL DEFAULT now()
);

CREATE INDEX fediverse_follows_actor_idx ON fediverse_follows (actor_id, state);

-- The other direction: remote accounts that follow THIS actor. Our posts
-- fan out to their inboxes; the verbatim Follow activity is kept for the
-- Accept we owe them.
CREATE TABLE fediverse_followers (
  id uuid PRIMARY KEY DEFAULT gen_random_uuid(),
  actor_id uuid NOT NULL REFERENCES fediverse_actors (id) ON DELETE CASCADE,
  remote_actor text NOT NULL CHECK (length(remote_actor) <= 2000),
  remote_handle text NOT NULL DEFAULT '' CHECK (length(remote_handle) <= 200),
  inbox text NOT NULL CHECK (length(inbox) <= 2000),
  follow_activity jsonb NOT NULL DEFAULT '{}'::jsonb,
  UNIQUE (actor_id, remote_actor),
  created_at timestamptz NOT NULL DEFAULT now()
);

CREATE INDEX fediverse_followers_actor_idx ON fediverse_followers (actor_id);

CREATE TABLE fediverse_posts (
  id uuid PRIMARY KEY DEFAULT gen_random_uuid(),
  actor_id uuid NOT NULL REFERENCES fediverse_actors (id) ON DELETE CASCADE,
  -- This server's canonical object URI (the id remote servers dedupe on).
  object_uri text NOT NULL UNIQUE CHECK (length(object_uri) <= 2000),
  content_html text NOT NULL CHECK (length(content_html) <= 20000),
  -- [{uri, media_id, mime}] — media rows this post publishes.
  attachments jsonb NOT NULL DEFAULT '[]'::jsonb,
  deleted_at timestamptz, -- tombstone: the object existed once
  created_at timestamptz NOT NULL DEFAULT now(),
  created_by uuid REFERENCES users (id) ON DELETE SET NULL
);

CREATE INDEX fediverse_posts_actor_idx ON fediverse_posts (actor_id, created_at DESC);

CREATE TABLE fediverse_deliveries (
  id uuid PRIMARY KEY DEFAULT gen_random_uuid(),
  post_id uuid NOT NULL REFERENCES fediverse_posts (id) ON DELETE CASCADE,
  inbox text NOT NULL CHECK (length(inbox) <= 2000),
  activity jsonb NOT NULL,
  attempts integer NOT NULL DEFAULT 0 CHECK (attempts >= 0),
  next_attempt_at timestamptz NOT NULL DEFAULT to_timestamp(0),
  last_error text NOT NULL DEFAULT '' CHECK (length(last_error) <= 500),
  delivered_at timestamptz,
  UNIQUE (post_id, inbox)
);

CREATE INDEX fediverse_deliveries_due_idx ON fediverse_deliveries (next_attempt_at)
  WHERE delivered_at IS NULL;

CREATE TABLE fediverse_items (
  id uuid PRIMARY KEY DEFAULT gen_random_uuid(),
  actor_id uuid NOT NULL REFERENCES fediverse_actors (id) ON DELETE CASCADE,
  -- The remote object/activity URI: the dedupe key (retrying senders).
  remote_uri text NOT NULL UNIQUE CHECK (length(remote_uri) <= 2000),
  actor_url text NOT NULL CHECK (length(actor_url) <= 2000),
  actor_handle text NOT NULL DEFAULT '' CHECK (length(actor_handle) <= 200),
  -- note | announce | like — the timeline renders each differently.
  kind text NOT NULL CHECK (kind IN ('note', 'announce', 'like')),
  -- Remote HTML: sanitized at render (feeds/board rules), never trusted.
  content_html text NOT NULL DEFAULT '' CHECK (length(content_html) <= 20000),
  published_at timestamptz,
  attachments jsonb NOT NULL DEFAULT '[]'::jsonb,
  created_at timestamptz NOT NULL DEFAULT now()
);

CREATE INDEX fediverse_items_actor_idx ON fediverse_items (actor_id, created_at DESC);

CREATE TABLE fediverse_item_reads (
  user_id uuid NOT NULL REFERENCES users (id) ON DELETE CASCADE,
  item_id uuid NOT NULL REFERENCES fediverse_items (id) ON DELETE CASCADE,
  read_at timestamptz NOT NULL DEFAULT now(),
  PRIMARY KEY (user_id, item_id)
);

CREATE TABLE fediverse_media (
  id uuid PRIMARY KEY DEFAULT gen_random_uuid(),
  actor_id uuid NOT NULL REFERENCES fediverse_actors (id) ON DELETE CASCADE,
  remote_uri text NOT NULL UNIQUE CHECK (length(remote_uri) <= 2000),
  mime text NOT NULL DEFAULT 'application/octet-stream'
    CHECK (length(mime) <= 100),
  size bigint NOT NULL CHECK (size >= 0),
  -- The cached bytes' chunk hashes in stream order: gc counts every element
  -- of this array as a referrer of that chunk.
  hashes jsonb NOT NULL DEFAULT '[]'::jsonb,
  cached_at timestamptz NOT NULL DEFAULT now()
);

CREATE INDEX fediverse_media_actor_idx ON fediverse_media (actor_id, cached_at);

-- Remote signer keys, cached by keyId URL so every inbox POST does not
-- re-fetch the peer's actor document.
CREATE TABLE fediverse_remote_keys (
  key_id text PRIMARY KEY CHECK (length(key_id) <= 2000),
  public_key_pem text NOT NULL CHECK (length(public_key_pem) <= 1000),
  fetched_at timestamptz NOT NULL DEFAULT now()
);

-- Admin-managed blocklist: fetch, follow and inbox refuse these domains.
CREATE TABLE fediverse_blocked_domains (
  domain text PRIMARY KEY CHECK (domain <> '' AND length(domain) <= 200),
  created_by uuid REFERENCES users (id) ON DELETE SET NULL,
  created_at timestamptz NOT NULL DEFAULT now()
);
