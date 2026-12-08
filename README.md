# Ether

Self-hosted file sync and share service. C++23, Boost.Asio/Beast coroutines,
PostgreSQL, files stored content-addressed and compressed (zstd), a native Qt 6
client, a web UI, and a scrii-powered plugin system.

Status: **M0 — foundation**. Architecture, data model, sync protocol, plugin
architecture, deployment, security model and the full roadmap live in
[docs/design/ether-design.drawio](docs/design/ether-design.drawio).

## Layout

```
apps/etherd/        server daemon (entry point)
apps/ether-tray/    Qt 6 desktop client + tray folder-sync agent
apps/web/           web UI (TypeScript SPA, Vite build)
libs/ethercore/     core library: config, logging, plugin host
external/scrii/     vendored scrii engine (git submodule, engine-only build)
external/blake3/    vendored BLAKE3 reference C library (git submodule)
cmake/              shared CMake helpers
tests/              Catch2 test suite
examples/           example configuration
docs/design/        design diagrams (draw.io, 7 pages)
```

## Requirements

- CMake ≥ 3.28, Ninja, a C++23 compiler (GCC 13+, Clang 16+)
- Boost (asio, beast, url, json), OpenSSL, zstd — system packages
- spdlog — used from the system when installed, fetched automatically otherwise
- libpq (Arch: `postgresql-libs`) and libargon2
- A local PostgreSQL for the DB-backed tests (they SKIP without one)

Vendored submodules: the scrii engine and the BLAKE3 reference C library.

```sh
git submodule update --init
```

## The scrii engine

etherd embeds [scrii](https://codefloe.com/okina/scrii) for two things:

- **Configuration** — `ether.scr` is a scrii script that assigns a `config`
  object. It runs on a *guarded* engine: default-deny capabilities (no stdlib,
  no filesystem, no network) and a tight budget (1 MiB / 100k steps / 500 ms),
  so a broken or hostile config fails fast instead of hanging boot.
- **Plugins** (from M6) — per-plugin guarded engines behind a capability bridge.

The engine is vendored as a submodule and built engine-only
(`PACKAGE_INTERPRETER=OFF`): no `scrii` REPL binary ships with etherd.

```sh
git submodule update --init external/scrii
```

## Build

```sh
cmake --preset debug
cmake --build --preset debug
ctest --preset debug
```

Presets: `debug` / `release` / `sanitize` (system dependencies) and
`ci-release` / `ci-sanitize` (vcpkg manifest, requires `VCPKG_ROOT`).
`ether.scr` is optional — without it etherd uses built-in defaults.

```sh
./build/debug/apps/etherd/etherd --config examples/ether.scr --check
```

## Web UI

The web client (`apps/web`) is a dependency-free TypeScript SPA (Vite build,
Web Components-style modules, hash routing). Build it and point etherd at the
output — relative `web.root` paths resolve against the etherd working
directory:

```sh
cd apps/web && npm install && npm run build   # -> apps/web/dist
```

```sh
# ether.scr
web: { root: "apps/web/dist" }
```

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

## Plugin host

Plugins live in `plugins/<kind>/plugin.scr` — a scrii bundle that assigns a
`plugin` object (`kind`, `name`, `icon`, `version`) and defines hooks:
`fn on_commit(ctx, event)` on file uploads, `fn render(ctx)` returning a
declarative UI tree, and `fn on_action(ctx, action, payload)` handling UI
events. Etherd loads every bundle into its own guarded scrii engine (budgets,
no stdlib) and registers native services: `db_put`/`db_query`/`db_delete`
(space-scoped records in the `plugin_records` table), `image_meta(bytes)`
(EXIF decode) and `text_diff(old, new)` (line diff). Spaces carry the
plugin's kind; both clients fetch `/spaces/{id}/view` and render the
primitive tree (`vstack`, `grid`, `card`, `modal`, `img`, `kv`, `form`,
`button`, `upload`, …) with the same generic renderer — web
(`plugin-view.ts`) and Qt (`plugin_page.cpp`) — so a new space type needs
zero C++ or TypeScript. The bundled **pictures** plugin builds a photo
gallery with EXIF metadata and lazy cached thumbnails
(`/nodes/{id}/thumb`); **board** is a message board that stores threads and
replies entirely in plugin records.

## Native sync client

`libs/etherclient` is a Qt-free core (Boost.Beast HTTP, typed API, folder
sync engine) shared by the tray app and the test suite. Each pass pushes
local changes (FastCDC chunking + BLAKE3, hash-addressed chunk upload with
server-side verification and cross-client dedup) and reconciles the remote
tree into the folder; the server keeps conflicted copies on races.

`apps/ether-tray` (built automatically when Qt 6 is found) is the desktop
client: spaces sidebar with creation, file browser (chunked upload with
dedup, download, mkdir, trash), groups management and folder bindings —
all API work on a worker thread. As a tray agent it binds spaces to local
folders, syncs on inotify events (debounced) with a periodic fallback,
and pauses/resumes from the tray menu. Session token and bindings live in
QSettings (`~/.config/ether/ether-tray.conf`); a secret-service keychain is
planned. Plaintext HTTP only for now — TLS listeners are not dialed yet.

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

The operator and plugin-author book lives in `docs/book` (render with
`mdbook build docs/book`): quickstart, admin guide, plugin SDK, performance
and security. The security posture is documented in
[docs/security/threat-model.md](docs/security/threat-model.md) (STRIDE) and
[docs/security/asvs-checklist.md](docs/security/asvs-checklist.md) (OWASP
ASVS L2).

## CI

GitHub Actions on every push/PR: clang-format check, build + test matrix
(gcc / clang, vcpkg with binary caching), and an ASan+UBSan job.
