# Federation pairing

Design for the admin-driven request/approve pairing. Implemented in this
tree; the `[[friends]]` config era is gone — the only federation-shaped
config key is the optional `server.domain` identity, everything else is
admin-page work.

## Friends across servers (TOFU)

- Local users are available directly — no request step exists for them.
  Friendships are the remote-user mechanism: `myfriend@theirdomain.example`.
- The Sharing page owns the flow: add by handle, pending incoming
  (accept/deny), pending outgoing (awaiting/cancel), accepted (unfriend).
- First contact with an unpinned server rides the TOFU introduce:
  `POST /federation/v1/social/introduce`, signed inline against the claimed
  instance key like a pairing request. The peer pins the sender as
  `mode='social'` (its admin sees the pin with the fingerprint and can
  promote or revoke), stores the pending row, and answers with the ONLY
  disclosure — whether the one named user exists, their chat key, and the
  peer's own instance key. No server ever lists another server's users.
- Accepted friends behave like local users in chats, contacts and pickers,
  but only for whoever befriended them: the users directory stays
  local-only, and remote people enter the merged chat-people list solely
  through the befriender's friendships.
- An introduce may never replace an existing pin's key: a re-introduce must
  carry the pinned key, and a different one answers 409 — otherwise anyone
  who could reach the server could claim a victim domain and inherit its
  channel. Key loss is the admin's revoke and re-pair.
- Space sharing across a server needs `mode='paired'` on both sides: grants
  to federated principals (direct or via a group with remote members) are
  refused until the admins pair, space events from a social-only emitter
  are dropped by the applier, and the space-session mint refuses social
  pins. Chat and friendships ride the social pin fine.

## Pairing

- The running peer set is database-resident (`federation_peers`);
  `fed::instance` pins are mutated at runtime by approve/revoke.
- Pairing flow: admin A enters `example.ca` → A signs a pairing request with
  its instance key and POSTs `/federation/v1/pair/request` (the request body
  carries A's domain + public key; the signature is verified INLINE against
  that claimed key — the approve click is the trust act). B's admin sees the
  request (domain, fingerprint) and approves or denies. A polls
  `/federation/v1/pair/status`; the approved payload carries B's public key.
- Only the receiver ever holds an approve prompt. One ask is pending between
  two servers at a time: asking a domain back while their ask sits pending is
  refused ("approve or deny their request"), and a landing pair/request
  flips any of our own pending outbound rows for that domain to inbound.
  Nothing auto-pairs — both admins clicking "request" still leaves exactly
  one prompt, on the receiver.
- Cancelling our own ask (or denying theirs) propagates: the cancel dials a
  signed `/federation/v1/pair/withdraw` (verified inline against the key
  their request landed with) so the peer's prompt dies and any pairing their
  earlier approve had already made is severed; a deny is answered to the
  requester's status poll as `denied`, which retires their waiting row.
  An unreachable peer keeps its prompt until their admin denies it there.
- Roles derive from a domain-name tie-break both sides compute identically:
  the lexicographically smaller domain dials (`pair = "client"`), the other
  serves (`pair = "server"`). Complementary by construction, no conferring.
- Denied requests are kept for audit (the key record stays with the row) and
  rate-limit nothing structurally: a re-request flips the row back to
  pending; the admin gate is the protection. Revoking a peer unpins it,
  prunes that domain's shadows, mirrors and grants (same rule as the
  boot-time unfriend), and sends a best-effort signed revocation notice so
  the peer unpins and prunes too — an unreachable peer stays paired until
  its admin revokes manually.

## Threat model

The pairing request is signed inline by the claimed key and delivered over
the peer's TLS, so approving means "I trust this domain + this key
fingerprint". Domain control + a valid cert is the minimum bootstrap
assurance for public-CA deployments; the admin-visible fingerprint is the
human check.

## Phases

1. Peers in DB (migrations 060-062 re-create the pairing, social and
   space-access tables after the 048 removal; fed runtime switch).
2. Pairing endpoints + admin UI (request/approve/deny/revoke).
3. Revocation propagation (signed notice) + role tie-break.

The DR backup exchange (sealed kits pushed to a backup peer, wipe-out
recovery) was designed and prototyped on top of this but removed before
commit — cross-server backups were judged more operational burden than
value; use the operator backup script instead.
