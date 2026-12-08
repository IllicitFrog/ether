# Ether STRIDE Threat Model

Scope: a single-node self-hosted `etherd` (HTTP API + web UI + WebSocket
events), its PostgreSQL database, the on-disk object store, the scrii plugin
runtime, the Qt desktop client, and public share links. Trust boundaries are
(1) internet → etherd, (2) etherd → postgres/storage (localhost), (3) scrii
engine → host services, (4) etherd → share-link visitors.

Legend: ✅ mitigated in code (with tests where practical), 🟡 partially
mitigated / accepted risk, ❌ open.

## Spoofing

| Threat | Mitigation | Status |
| --- | --- | --- |
| Password guessing on `/auth/login` | argon2id hashing; per-email fixed-window rate limit (429 after budget, `auth_limits`) + test in `auth_e2e_test` | ✅ |
| Session token theft/replay | 256-bit random tokens, stored **hashed** (SHA-256) in `sessions`; revocation on logout; disabled users fail session resolution | ✅ |
| Share-link token guessing | 256-bit random tokens; optional argon2id share password; expiry TTLs | ✅ |
| Stolen master key replay against store | AEAD (encrypt-then-MAC) fails closed on tamper; key file mode 0600 | ✅ |
| WebSocket spoofing | `/events` requires a valid bearer token and a space the principal can access | ✅ |
| TLS interception | Configured cert/key pair required together; plain HTTP only on the ops listener bound to localhost | ✅ |

## Tampering

| Threat | Mitigation | Status |
| --- | --- | --- |
| Chunk corruption/tampering at rest | BLAKE3 hash addressing: content is verified on every read; tampered objects fail authentication (`store_test`) | ✅ |
| Manifest lies (declared hash ≠ bytes) | Server verifies hash on verified-chunk upload; plain path records but never trusts client hashes for dedup keys | ✅ |
| Path traversal in node names | Name validation + tree-scoped node operations (space membership enforced on every route) | ✅ |
| Plugin script escaping its sandbox | Guarded scrii engines: budgeted heap/steps/wall-clock, no stdlib; host services are the only bridge | ✅ |
| Plugin record injection across spaces | `db_put`/`db_query`/`db_delete` are compiled with the request's `space_id`; records cannot leave the space | ✅ |
| UI-tree injection from plugins | Plugins return declarative trees rendered by fixed primitive renderers (no `innerHTML`, no script eval) | ✅ |
| Audit log tampering | Append-only inserts; no update/delete path exists in code | ✅ |
| CSRF on the web UI | No cookies: auth is a bearer token in `sessionStorage`, never auto-attached by the browser | ✅ |
| Clickjacking | `X-Frame-Options: DENY` on all static responses | ✅ |

## Repudiation

| Threat | Mitigation | Status |
| --- | --- | --- |
| Admin actions denied | `audit_log` records actor, action, target, detail (M7) | ✅ |
| File changes denied | `journal` append-only event log with cursors | ✅ |

## Information Disclosure

| Threat | Mitigation | Status |
| --- | --- | --- |
| Plaintext data on disk | AEAD at rest with a generated master key (default on) | ✅ |
| Metadata leakage to grantees | Grants are per node (or subtree); trash and grant management are owner-only | ✅ |
| Share-link password bypass | Password verified server-side per request; wrong password keeps the share locked | ✅ |
| Timing oracle on login (user exists?) | Dummy-hash verification for unknown emails keeps timing flat | ✅ |
| EXIF/GPS exposure | Photo metadata only served to space members (viewer+) | ✅ |
| Secret leakage in logs | Tokens are never logged; problem responses carry no internals on 5xx | 🟡 (log hygiene is convention, not enforced) |
| Error-message oracles | RFC 9457 problems with fixed messages; 5xx handlers log details server-side only | ✅ |

## Denial of Service

| Threat | Mitigation | Status |
| --- | --- | --- |
| Oversized bodies | Per-request body limit (64 MiB default) | ✅ |
| Slowloris | Idle timeouts on all streams | ✅ |
| Runaway plugin scripts | Sandbox budgets (heap/steps/wall-clock) per engine | ✅ |
| Plugin deadlocks blocking requests | Per-engine mutex; host db calls run on a private io_context with an overall wall-clock budget | ✅ |
| Unbounded plugin queries | `db_query` limit clamped to 1000 | ✅ |
| Auth endpoint flooding | Rate limiting per email; global flood still possible | 🟡 (single-node accepted; reverse proxy recommended in deployment docs) |
| Disk exhaustion | Per-user quotas tracked; chunk GC with refcounts | ✅ |

## Elevation of Privilege

| Threat | Mitigation | Status |
| --- | --- | --- |
| Non-admin reaching `/api/v1/admin/*` | Role gate on every admin route (`admin_e2e_test`) | ✅ |
| Grantee escalating to owner | Roles are viewer/editor/owner; grants and role changes are owner-only | ✅ |
| Self-disable / self-demote lockouts | Admins cannot disable themselves; demotion of the last admin is a documented operational risk | 🟡 |
| Public links used for writes | Public links are hard-coded read-only (`create_share` rejects `perms != "read"`) | ✅ |
| scrii `db_*` services touching other spaces | Space scoping is enforced by the host, not the script | ✅ |
| Envelope format confusion | AEAD nonce/AD binding; versioned envelope format | ✅ |

## Open items (tracked for post-1.0)

- Log-hygiene enforcement (structured redaction pass) — 🟡 above.
- IP-scoped (not just email-scoped) auth throttling behind a trusted proxy
  header — needs deployment story first.
- Per-space storage quotas (per-user quotas exist; spaces are bounded by their
  owner's quota only via commit checks).
