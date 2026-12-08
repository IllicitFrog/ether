# OWASP ASVS L2 Checklist

How Ether satisfies the Application Security Verification Standard, Level 2,
for a single-node self-hosted deployment. "Code" pointers reference the
implementation; "Test" pointers reference the verifying test binary
(`ctest` names).

## V2 Authentication

| Control | Implementation | Verification |
| --- | --- | --- |
| 2.1 Password security | argon2id with per-hash salts; 8..1024 char policy | `argon2id hash and verify round-trip`, `salts differ between calls` |
| 2.2 Login throttling | per-email fixed-window limiter → 429 | `auth end-to-end over TLS / login brute force is throttled` |
| 2.4 Credential storage | tokens stored SHA-256 hashed, never plaintext | `tokens are stored hashed, never in the clear` |
| 2.5 Session lifecycle | logout revocation, 7-day TTL, disabled users invalidated | `sessions round-trip and revoke`, `admin e2e` |
| 2.7 Timing attacks | dummy-hash verification on unknown emails | code: `dummy_hash()` in `etherapi` |

## V3 Session Management

| Control | Implementation | Verification |
| --- | --- | --- |
| 3.x Token entropy | 256-bit CSPRNG tokens | `sessions round-trip and revoke` |
| 3.x No URL tokens | bearer headers; the single exception (`?token=` on `/thumb`) is for `<img>` tags on authenticated routes only | `scrii plugins drive spaces…` |

## V4 Access Control

| Control | Implementation | Verification |
| --- | --- | --- |
| 4.1 Default deny | every route resolves role on space/node first | `grants let groups…`, repo tests |
| 4.2 Ownership | grants, shares, trash, admin routes are owner/admin gated | `admin api manages…`, `share links…` |
| 4.3 Public links | read-only, optional password + expiry | `share links with password and expiry` |

## V5 Validation & Encoding

| Control | Implementation | Verification |
| --- | --- | --- |
| 5.x Input parsing | typed JSON bodies, strict field requirements; RFC 9457 problems | `400 for unparseable targets`, problem tests |
| 5.x File content | content-defined chunking + hash verification | `tampered objects fail verification on read` |
| 5.x Parser fuzzing | EXIF/chunker/router fuzz harness with seed corpus replay in ctest; libFuzzer target opt-in with clang | `fuzz corpus replay`, `fuzz libfuzzer 5s smoke` |

## V6 Cryptography

| Control | Implementation | Verification |
| --- | --- | --- |
| 6.x At-rest crypto | AEAD (encrypt-then-MAC), random nonces, versioned envelopes | `aead round-trips`, `tampered ciphertext fails authentication` |
| 6.x Key management | generated master key, 0600, backup/restore drill | `master key is created once with mode 0600`, `scripts/restore-drill.sh` |
| 6.x Hashing | BLAKE3 for content addressing | `blake3 matches the reference empty-input digest` |

## V7 Error Handling & Logging

| Control | Implementation | Verification |
| --- | --- | --- |
| 7.x Structured errors | RFC 9457 problem+json everywhere | problem tests |
| 7.x Audit trail | append-only `audit_log` for admin/auth-significant actions | `admin api manages… audit trail` |
| 7.x No secret logging | tokens excluded from request logs | review + convention |

## V8 Data Protection

| Control | Implementation | Verification |
| --- | --- | --- |
| 8.x Encryption at rest | object store + thumbnails AEAD-encrypted | `objects on disk are encrypted envelopes` |
| 8.x Transport | TLS listener for the API surface (cert/key must be set together) | `tls cert and key must be set together` |

## V9 Communications

| Control | Implementation | Verification |
| --- | --- | --- |
| 9.x WebSocket auth | `/events` requires bearer + space access | `two clients converge…` |

## V10 Malicious Code

| Control | Implementation | Verification |
| --- | --- | --- |
| 10.x Plugin sandboxing | guarded scrii engines (no stdlib, budgets), host-scoped db services | `runaway scripts are bounded by the engine budget`, plugin e2e |
| 10.x Update integrity | plugins are admin-installed bundles on disk; enable/disable + reload gated by admin role | `admin api manages…` |

## V12 File Handling

| Control | Implementation | Verification |
| --- | --- | --- |
| 12.x Size limits | request body limits, chunk size bounds, plugin query limits | store/router tests |
| 12.x Filename safety | validated names, no client filesystem paths trusted | `spaces, dirs and files compose a tree` |

## V14 Configuration

| Control | Implementation | Verification |
| --- | --- | --- |
| 14.x Config sandboxing | `ether.scr` runs on a guarded engine; no stdlib | `config scripts have no stdlib access` |
| 14.x Secure defaults | encryption on, sane budgets, localhost ops listener | config tests |

## Known gaps (accepted, documented)

- Auth throttling is email-scoped, not IP-scoped (no trusted-proxy story yet).
- The single-instance deployment model assumes an operator-controlled reverse
  proxy for internet exposure (TLS termination guidance in the book).
