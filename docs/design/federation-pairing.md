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
  its admin revokes manually. Denying a request whose pairing already went
  through is a revoke in disguise: it severs the pin, the peers row and the
  sync cursors exactly like a revoke, so a deny can never leave a one-sided
  pairing behind.

## Lifecycle: sever, outage, re-pair

What each transition leaves behind — the invariants that make churn safe:

- **Sever (deny / withdraw / revoke, either side):** the peers row, the
  runtime pin, the space-access registry and the sync cursors all go;
  shadows are pruned except for keep-domains (friends, group members, chat
  participants). Friendship rows, conversation mirrors and chat keys
  survive by design, so a re-pair reconnects the graph untouched.
- **Cursors are pairing-scoped:** a sever deletes `federation_state` for the
  domain. A peer whose database was rebuilt restarts its outbox sequence at
  1 — a kept pull cursor would silently skip its new events. Re-pairing
  resyncs from zero; applies are idempotent (uuid dedup, upserts), and
  undelivered outbox rows survive the reset.
- **While severed,** events for that domain queue as dead letters (bounded
  by activity). On re-pair they replay and converge — offline-queue
  semantics, not loss. For a pair that is gone forever, the rows are
  harmless; an operator can `DELETE FROM federation_outbox WHERE domain = …`
  to reclaim them.
- **Outages:** the client loop ticks every 3 s and backs off to 30 s while a
  friend is unreachable; cursors resume where they left off, and the
  ack-based pull redelivers anything whose response never landed. A server
  restart reloads pins from `federation_peers` and cursors from
  `federation_state` — no re-pair needed.
- **Re-pair after revoke:** a fresh ask and a fresh approve on both sides.
  The domain-name tie-break recomputes the same roles; kept shadows
  reconnect on the first synced event.

## Threat model

The pairing request is signed inline by the claimed key and delivered over
the peer's TLS, so approving means "I trust this domain + this key
fingerprint". Domain control + a valid cert is the minimum bootstrap
assurance for public-CA deployments; the admin-visible fingerprint is the
human check.

For chat (E2EE) specifically, federation changes the trust surface in ways
worth stating plainly:

- **Servers see metadata, never content.** Both homes see who is in which
  conversation, titles, timestamps, read receipts and sender names in
  notifications. Bodies are opaque ciphertext to every server.
- **A participant's home server is trusted with their availability, not
  their secrets.** It can withhold or delay its citizen's mail, and — since
  key bags are opaque blobs — it can fabricate a key-era replace for a
  conversation its citizen is in, locking the era until members re-rotate.
  Disruptive, recoverable, inherent to server-held membership with
  client-held keys.
- **No forward secrecy.** Eras are static ECDH wraps of one long-term,
  vault-sealed chat key per user. A leaked private key exposes what that
  key wrapped; rotation protects the future, not the past.
- **TOFU is only as strong as first contact.** A MITM during the very first
  introduce can shadow the pin; the fingerprint is the human backstop.
  What a first-contact request can NEVER do is replace an existing pin's
  key — a different key on a pinned domain answers 409, so identity theft
  of an established peer requires its actual key or an admin action.
- **Event state is pinned to its kind:** a friend-request may only ask, only
  a friend-response answers, and notifications/read notices may only touch
  the emitter's own citizens' copies. A peer cannot force-accept a
  friendship, silence another peer's users, or remove members from a home
  conversation beyond pulling its own citizen out.
- **Replay protection is ringed per peer** (512 nonces each within the
  30 s window): one peer cannot evict another peer's entries by flooding
  its own validly signed requests, and a replayed request inside the
  window is rejected outright.

## Phases

1. Peers in DB (migrations 060-062 re-create the pairing, social and
   space-access tables after the 048 removal; fed runtime switch).
2. Pairing endpoints + admin UI (request/approve/deny/revoke).
3. Revocation propagation (signed notice) + role tie-break.

The DR backup exchange (sealed kits pushed to a backup peer, wipe-out
recovery) was designed and prototyped on top of this but removed before
commit — cross-server backups were judged more operational burden than
value; use the operator backup script instead.
