-- Indexes the federation paths lean on: the applier resolves every inbound
-- event's conversation by (origin_domain, origin_uuid), space-meta/deleted
-- events filter the access registry by origin columns, and accepted
-- friendships are probed from both directions of the same pair.

CREATE INDEX conversations_origin_idx ON conversations (origin_domain, origin_uuid);

CREATE INDEX federation_space_access_origin_idx
  ON federation_space_access (origin_domain, origin_space_id);

-- 062 added a plain (user_id) index that the PK's own prefix already
-- provides; the origin index above is the one the PK cannot serve.
DROP INDEX IF EXISTS federation_space_access_user_idx;

CREATE INDEX friendships_accepted_addressee ON friendships (addressee) WHERE state = 'accepted';
CREATE INDEX friendships_accepted_requester ON friendships (requester) WHERE state = 'accepted';

CREATE INDEX federation_pair_requests_fingerprint ON federation_pair_requests (fingerprint);
