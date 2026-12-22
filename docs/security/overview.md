---
sidebar_position: 1
---

# Security

Two documents govern Ether's security posture:

- [STRIDE threat model](threat-model.md) — per-component threats,
  mitigations and accepted risks.
- [OWASP ASVS L2 checklist](asvs-checklist.md) — control-by-control
  mapping to code and tests.

Operational highlights:

- Encryption at rest is on by default (AEAD; master key generated with mode
  0600 — back it up, see the [Admin Guide](/admin/)).
- Expose etherd to the internet through a TLS-terminating reverse proxy; the
  built-in TLS listener also works (set `tls.cert`/`tls.key`
  together in `ether.toml`).
- Login is throttled per username and per source IP (429 after the per-minute budget); disabled
  accounts are locked out of both login and existing sessions.
- Admin actions are audited (`/api/v1/admin/audit`, `etherctl audit`).
- Parsers that touch untrusted bytes (EXIF, chunker, URL router) have a fuzz
  harness: a seed-corpus replay runs in every `ctest`, and a libFuzzer build
  is available with clang:

  ```sh
  cmake -S . -B build/fuzz -DETHER_ENABLE_FUZZING=ON -G Ninja
  cmake --build build/fuzz --target ether_fuzz_libfuzzer
  ./build/fuzz/tests/ether_fuzz_libfuzzer -max_total_time=300 tests/fuzz/corpus
  ```
