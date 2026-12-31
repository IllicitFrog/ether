# Ether

Self-hosted file sync and share service. C++23, Boost.Asio/Beast coroutines,
PostgreSQL, files stored content-addressed and compressed (zstd), a native Qt 6
client, a web UI, and native space kinds (files, gallery, message board).

Status: the foundation milestones (HTTP + middleware, connection pool,
migrations, argon2id auth, `/healthz` + `/metrics`) are done; current work is
federation, end-to-end-encrypted chat, the password vault and native space
kinds. Architecture, data model, sync protocol, deployment, security model
and the full roadmap live in
[docs/design/ether-design.drawio](docs/design/ether-design.drawio).

## Layout

```
apps/etherd/        server daemon (entry point)
apps/ether-tray/    Qt 6 desktop client + tray folder-sync agent
apps/web/           web UI (TypeScript SPA, Vite build)
libs/ethercore/     core library: TOML config, logging
external/blake3/    vendored BLAKE3 reference C library (git submodule)
cmake/              shared CMake helpers
tests/              Catch2 test suite
examples/           example configuration
docs/design/        design diagrams (draw.io, 8 pages)
```

## Requirements

- CMake ≥ 3.28, Ninja, a C++23 compiler (GCC 13+, Clang 16+)
- Boost (asio, beast, url, json), OpenSSL, zstd, tomlplusplus — system packages
- spdlog — used from the system when installed, fetched automatically otherwise
- libpq (Arch: `postgresql-libs`) and libargon2
- A local PostgreSQL for the DB-backed tests (they SKIP without one)

Vendored submodule: the BLAKE3 reference C library.

```sh
git submodule update --init
```

## Build

```sh
cmake --preset debug
cmake --build --preset debug
ctest --preset debug
```

Presets: `debug` / `release` / `sanitize` (system dependencies) and
`ci-release` / `ci-sanitize` (vcpkg manifest, requires `VCPKG_ROOT`).
`ether.toml` is optional — without it etherd uses built-in defaults.

```sh
./build/debug/apps/etherd/etherd --config examples/ether.toml --check
```

## Configuration

`ether.toml` (TOML, parsed with tomlplusplus) configures the listener, TLS,
database, storage and web root. Absent fields keep their defaults; bad values
fail fast at boot with the offending key.

```toml
[server]
host = "127.0.0.1"
port = 8080

[db]
dsn = "host=/run/postgresql dbname=ether"

[tls]
cert = "cert.pem"
key = "key.pem"

[web]
root = "apps/web/dist"
```

## Web UI

The web client (`apps/web`) is a TypeScript SPA (Vite build, hash routing).
Build it and point etherd at the output — relative `web.root` paths resolve
against the etherd working directory:

```sh
cd apps/web && npm install && npm run build   # -> apps/web/dist
```

```toml
# ether.toml
[web]
root = "apps/web/dist"
```

## Space kinds

Spaces are typed, and every kind ships native on the server **and** both
clients (the Qt app mirrors the web — hard rule):

- **files** — the classic browser: chunked upload with dedup, versions, trash,
  search, sharing (grants inherit down the tree; only the owner manages them).
- **gallery** — a media gallery over the same node tree: folders, thumbnail
  grid, click-to-enlarge lightbox with EXIF details for photos (indexed on
  upload into `photo_meta`) and inline playback for videos.
- **calendar, recipes, messages (E2EE chat), vault** — further native kinds;
  the vault and chat keys are sealed client-side, and paired servers can
  federate chat across closed friend pairs.
- **board** — a message board with threads and replies; bodies are rich HTML
  authored in a WYSIWYG editor and sanitized with DOMPurify (the Qt client
  renders the same sanitized subset).

## Sharing model

Two mechanisms, both enforced server-side on every node operation:

- **Public links** — read-only token URLs per file or folder, optional
  password (argon2id) and expiry. Anyone with the link can view/download.
- **Grants** — share a whole space or a single subtree with a **user** or a
  **group** as `viewer` (read-only) or `editor` (upload/commit/rename/trash).
  Grants inherit down the tree; only the space owner manages grants and
  groups. Grantee uploads count against the space owner's quota; the trash
  bin and search stay owner-only. WebSocket journal events fan out to every
  grant holder of a space.

## Native sync client

`libs/etherclient` is a Qt-free core (Boost.Beast HTTP, typed API, folder
sync engine) shared by the tray app and the test suite. Each pass pushes
local changes (FastCDC chunking + BLAKE3, hash-addressed chunk upload with
server-side verification and cross-client dedup) and reconciles the remote
tree into the folder; the server keeps conflicted copies on races.

`apps/ether-tray` (built automatically when Qt 6 is found) is the desktop
client: spaces sidebar with creation, per-kind pages (files browser, photos
gallery, message board), groups management and folder bindings — all API
work on a worker thread. As a tray agent it binds spaces to local folders,
syncs on inotify events (debounced) with a periodic fallback, and
pauses/resumes from the tray menu. HTTPS by default with a self-signed LAN
cert toggle. Session token and bindings live in QSettings
(`~/.config/ether/ether-tray.conf`); a secret-service keychain is planned.

Served with a strict security header set: CSP (`default-src 'self'`, no
inline script/style), `X-Content-Type-Options`, `frame-ancestors 'none'`,
`Referrer-Policy: no-referrer`, `Permissions-Policy`. Hashed assets under
`/assets/` are cached immutable; everything else revalidates. API paths under
`/api/` never fall through to the SPA.

## Testing

Unit tests run standalone. Database-backed tests (migrations, sessions, the
TLS auth end-to-end suite) need a reachable PostgreSQL and otherwise SKIP:

```sh
createdb ether_test
ctest --preset debug
```

Override the target database with `ETHER_TEST_DSN` (a libpq DSN), e.g. for a
CI service container: `host=127.0.0.1 port=5432 dbname=ether_test user=ether
password=ether`.

The untrusted-input parsers (EXIF, chunker, URL router) have a fuzz harness:
a seed-corpus replay runs inside `ctest`, and a libFuzzer build is available
with clang:

```sh
cmake -S . -B build/fuzz -DETHER_ENABLE_FUZZING=ON -G Ninja
cmake --build build/fuzz --target ether_fuzz_libfuzzer
./build/fuzz/tests/ether_fuzz_libfuzzer -max_total_time=300 tests/fuzz/corpus
```

Performance budgets (p95 < 50 ms small API ops, ≥ 125 MiB/s chunk pipeline)
are checked by `apps/etherbench`, which boots the full stack in-process:

```sh
./build/debug/apps/etherbench/etherbench ops=200 size_mib=8
```

## Documentation

The operator docs live in `docs/` as a [docmd](https://github.com/mnesarho/docmd)
site (`cd docs && docmd build`, or `docs/publish.sh`): getting started, the
`etherctl` CLI, deployment, admin guide, performance budgets, recipes and
security. The security posture is documented in
[docs/security/threat-model.md](docs/security/threat-model.md) (STRIDE) and
[docs/security/asvs-checklist.md](docs/security/asvs-checklist.md)
(OWASP ASVS L2).

## CI

GitHub Actions carries two manual (`workflow_dispatch`) workflows for the
native tray: [tray-macos.yml](.github/workflows/tray-macos.yml) (macOS arm64
bundle) and [tray-windows.yml](.github/workflows/tray-windows.yml) (MSVC
installer). The server itself has no in-repo CI — verification is local per
[AGENTS.md](AGENTS.md): the clang-format gate plus gcc/clang builds with
ctest.
