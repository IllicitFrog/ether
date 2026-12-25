# AGENTS.md — working conventions for Ether

Hard constraints for anyone (human or agent) working in this repository.

## Hard rules

- **Never edit outside this repository.** Upstream projects (vendored code),
  system packages, global config: off limits unless explicitly asked in the
  current task.
- **No fixes without evidence.** Reproduce or capture the actual failure
  (build output, logs, failing test) before changing code; no speculative
  fixes.
- **No commits unless explicitly asked.** Never push.
- **Commit messages stay under 20 words.** The code carries the detail; the
  message says what changed and why in one breath. No essays.
- **No version pinning.** Track upstream: FetchContent uses branch refs
  (`GIT_TAG main`), vcpkg manifests carry no `builtin-baseline`, CI does not
  pin tool versions. Git submodules are the one mechanical exception (they
  always record a sha) — keep them at the upstream main tip and bump on
  update.
- **No local filesystem references.** No absolute paths, no local URLs in
  build files, scripts, docs or config. Everything must work from a fresh
  clone.
- **Everything clang-formatted.** `.clang-format` is law; run it before
  declaring code done:

  ```sh
  find apps libs tests -type f \( -name '*.cpp' -o -name '*.hpp' \) -print0 \
    | xargs -0 clang-format --dry-run --Werror
  ```

## Code style

- C++23, 4-space indent, 100 columns (clang-format enforced).
- Comments: at most 2 lines per block unless genuinely necessary — explain
  why, not what. Non-obvious safety footguns (e.g. include-order traps) count
  as necessary.
- First-party targets compile with the strict warning set from
  `cmake/ether-compiler-warnings.cmake`. Vendored headers are wrapped in
  diagnostic pragmas, never edited.

## Build, test, verify

```sh
cmake --preset debug && cmake --build --preset debug && ctest --preset debug
```

- gcc and clang must both stay green (CI matrix). Before declaring a change
  done, verify the other compiler:

  ```sh
  CC=gcc CXX=g++ cmake -S . -B build/gcc-check -G Ninja
  cmake --build build/gcc-check && ctest --test-dir build/gcc-check
  ```

- Behavior changes need tests. Config parsing rules (defaults, ranges,
  fail-fast) have tests in `tests/config_test.cpp` and must keep them.

## Project facts

- Server binary: `apps/etherd` (Boost.Asio coroutines). Config: `ether.toml`
  — TOML parsed with tomlplusplus (`libs/ethercore/src/config.cpp`).
- Space kinds are native and closed: files, gallery (EXIF on commit +
  media clients), board (sanitized HTML posts), calendar, recipes, messages
  (E2EE chat, federated across admin-paired servers — a user befriending
  `user@domain` on an unpaired server TOFU-pins it as a social contact;
  chat and friendships ride social pins, cross-server SPACE sharing needs
  the admins' pairing; friends live on the Sharing page, never a directory
  of another server's users), vaults, notes (collaborative
  line cards) and feeds (server-fetched RSS/Atom news page — outbound fetches
  honor the scraper's public-hosts-only SSRF guard). Audio spaces ride the
  node tree too: TagLib tags on commit (057), playlists + queue-aware shared
  transport (058), opt-in MusicBrainz lookup (verified TLS, 1 rps, side-table
  only — never rewrite committed files). `apps/ether-tray`
  is a thin native shell (tray, server picker, folder sync) hosting the web
  UI in a QtWebEngine view — new kinds need server routes plus web pages only.
- Design and roadmap: `docs/design/ether-design.drawio` (8 pages).
- Milestones: the foundation list (router + middleware, pool + migrations,
  argon2id auth, `/healthz` + `/metrics`) is done — current work is
  federation, E2EE chat, the vault and native space kinds.
- Security-sensitive invariants: auth gates match the NORMALIZED request
  path (`router::normalized_path`), never the raw target; quota charges and
  refunds both count CURRENT versions only; chunk refcounts count
  chunk_refs rows; restore manifests may not lie about chunk sizes; chat
  sends are accepted only under the conversation's CURRENT key era (a stale
  era would be unreadable forever), and a chat-key replace cuts every prior
  era on the home server and mirrors alike.
