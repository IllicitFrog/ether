# Federation pairing

Design for the admin-driven request/approve pairing. Implemented in this
tree; the `[[friends]]` config era is gone — the only federation-shaped
config key is the optional `server.domain` identity, everything else is
admin-page work.

## Pairing

- The running peer set is database-resident (`federation_peers`);
  `fed::instance` pins are mutated at runtime by approve/revoke.
- Pairing flow: admin A enters `example.ca` → A signs a pairing request with
  its instance key and POSTs `/federation/v1/pair/request` (the request body
  carries A's domain + public key; the signature is verified INLINE against
  that claimed key — the approve click is the trust act). B's admin sees the
  request (domain, fingerprint) and approves or denies. A polls
  `/federation/v1/pair/status`; the approved payload carries B's public key.
- There is always exactly one human approval for a one-directional
  request. A mutual request (both admins asked) pairs automatically: the
  peer's POST landing on our own pending outbound row IS the peer admin's
  consent (their server signed it), and the domain-name tie-break (smaller
  dials) gives both sides complementary roles without conferring. The
  sender never sees an approve prompt for their own request.
- Roles derive from a domain-name tie-break both sides compute identically:
  the lexicographically smaller domain dials (`pair = "client"`), the other
  serves (`pair = "server"`). Complementary by construction, no conferring.
- Denied requests are kept for audit and rate-limit nothing structurally:
  a re-request flips the row back to pending; the admin gate is the
  protection. Revoking a peer unpins it, prunes that domain's shadows,
  mirrors and grants (same rule as the boot-time unfriend), and sends a
  best-effort signed revocation notice so the peer unpins and prunes too —
  an unreachable peer stays paired until its admin revokes manually.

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
